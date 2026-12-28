"""Keep entry-point runtime loading wired to the exercised production loader."""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]


class ScenarioNameSourceContract(unittest.TestCase):
    def test_dispatch_uses_registered_scenario_names(self):
        client = ROOT / "src/luminumbra_client"
        core = client / "core"
        sources = [client / "main_client.cpp", ROOT / "src/startup/RuntimeEntry.cpp"]
        sources.extend(core.glob("RuntimeScenario*.cpp"))
        sources.extend(core.glob("RuntimeScenario*.h"))
        sources.extend(core.glob("ScenarioRunner*.cpp"))
        sources.extend(core.glob("ScenarioRunner*.h"))
        sources.extend(path for path in (core / "scenarios").rglob("*")
                       if path.suffix in {".cpp", ".h", ".hpp", ".inl"})
        scenario = (r"\b(?:(?:\w+(?:\.|->))*scenario(?:_name)?\b"
                    r"|ResolveRuntimeScenario\([^()]*\))")
        comparison = r"\s*[!=]=\s*"
        literal = r'"[^"\n]+"(?:sv|s)?'
        raw_match = re.compile(rf'{scenario}{comparison}{literal}|{literal}{comparison}{scenario}'
                               rf'|{scenario}\.compare\(\s*{literal}')
        for path in sorted(sources):
            with self.subTest(path=path.relative_to(ROOT)):
                source = re.sub(r'"(?:\\.|[^"\\])*"|//[^\n]*|/\*.*?\*/',
                                lambda match: " " if match[0].startswith(("//", "/*")) else match[0],
                                path.read_text(encoding="utf-8"), flags=re.DOTALL)
                matches = raw_match.findall(source)
                if matches:
                    self.fail(f"Use registered scenario names in {matches}")

    def test_shared_client_checks_scenario_name_before_creating_artifacts(self):
        source = (ROOT / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8")
        main = cpp_block(compact_cpp(source), "intmain(")
        admission = "ResolveRuntimeScenario(argc,argv)"
        self.assertIn(admission, main)
        # The --verdict-out placeholder is written first so a refusal leaves an
        # unmeasured verdict; every other output comes after the name check.
        self.assertLess(main.index("CaptureVerdict::WriteJson("), main.index(admission))
        for output in ("Log::Init()", "ParseRuntimePathOptions(argc,argv)"):
            self.assertLess(main.index(admission), main.index(output))


class StormReloadScenarioContract(unittest.TestCase):
    def read(self, relative):
        return (ROOT / relative).read_text(encoding="utf-8")

    def test_scenario_is_registered_and_enters_the_world_automatically(self):
        header = compact_cpp(self.read("src/luminumbra_client/core/RuntimeScenarioConfig.h"))
        config = compact_cpp(self.read("src/luminumbra_client/core/RuntimeScenarioConfig.cpp"))
        self.assertIn("X(storm_reload_smoke)", header)
        self.assertIn("config.storm_reload_smoke()", config)

    def test_session_directory_restore_covers_both_roundtrip_scenarios(self):
        header = compact_cpp(self.read("src/luminumbra_client/core/RuntimeScenarioConfig.h"))
        accessor = cpp_block(header, "boolrestores_session_directory()const")
        self.assertIn("persistence_roundtrip_smoke()", accessor)
        self.assertIn("storm_reload_smoke()", accessor)
        self.assertIn('persistence_phase=="load"', accessor)
        self.assertIn("!persistence_session_dir.empty()", accessor)
        main = compact_cpp(self.read("src/luminumbra_client/main_client.cpp"))
        self.assertIn("scenario_config.restores_session_directory()", main)
        self.assertNotIn("scenario_config.persistence_roundtrip_smoke()&&scenario_config"
                         ".persistence_phase==\"load\"", main)

    def test_driver_runs_once_on_the_first_ready_frame_and_writes_the_artifact(self):
        runner = compact_cpp(self.read("src/luminumbra_client/core/ScenarioRunnerDrive.cpp"))
        drive = cpp_block(runner, "boolScenarioRunnerImpl::driveStormReload()")
        self.assertIn("scenario_config.storm_reload_smoke()", drive)
        self.assertIn("scenario_ready", drive)
        self.assertIn("storm_reload_phase_attempted=true", drive)
        self.assertIn("StormReload::RunLoadPhase(", drive)
        self.assertIn("StormReload::RunSavePhase(", drive)
        self.assertIn("scenario_config.artifact_dir", drive)
        self.assertIn('"storm_reload_phase_"+phase_result.failure_reason', drive)
        self.assertIn("glfwSetWindowShouldClose(window,true)", drive)
        chain = cpp_block(runner, "ScenarioRunner::InGameDriveScenarioRunnerImpl::onGameStateInGame(")
        self.assertIn("driveStormReload()", chain)
        self.assertIn("storm_reload_phase_attempted",
                      compact_cpp(self.read("src/luminumbra_client/core/ScenarioRunnerImpl.h")))

    def test_capture_saves_a_full_snapshot_and_names_the_validator_artifacts(self):
        header = self.read("src/luminumbra_client/core/scenarios/StormReloadEvidence.h")
        source = compact_cpp(self.read("src/luminumbra_client/core/scenarios/StormReloadEvidence.cpp"))
        validator = self.read("tools/perf/storm_reload_evidence.py")
        self.assertIn("SaveFullSnapshotTo(session_dir)", source)
        # The save call itself lives behind the neutral access GameSession.cpp defines.
        session = compact_cpp(self.read("src/luminumbra_common/world/GameSession.cpp"))
        self.assertIn("SaveWorldStateTo(save_dir,&report,true)", session)
        self.assertIn('"at_save"', source)
        self.assertIn('"after_continuation"', source)
        self.assertIn('"at_load"', source)
        self.assertIn('"after_resume"', source)
        schema = re.search(r'kSchema = "([^"]+)"', header)[1]
        self.assertIn(schema, validator)
        for name in ("storm-reload-phase-save.json", "storm-reload-phase-load.json"):
            self.assertIn(name, header)

    def test_capture_module_is_built_into_the_qa_sources_and_the_headless_test(self):
        sources = self.read("src/luminumbra_client/sources.cmake")
        cmake = self.read("test/CMakeLists.txt")
        self.assertIn("core/scenarios/StormReloadEvidence.cpp", sources)
        self.assertIn("common/storm_reload_evidence_test.cpp", cmake)
        self.assertIn("storm_reload_evidence_test", cmake.split("LUMINUMBRA_GTEST_TARGETS", 1)[1])


def compact_cpp(source):
    source = source.replace("\r\n", "\n").replace("\r", "\n")
    tokens = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|//[^\n]*|/\*.*?\*/',
                        re.DOTALL)
    source = tokens.sub(lambda match: "" if match[0].startswith(("//", "/*"))
                        else match[0], source)
    return re.sub(r"\s+", "", source)


def cpp_block(source, anchor):
    if anchor not in source:
        raise AssertionError("missing C++ block: " + anchor)
    start = source.index("{", source.index(anchor))
    depth = 0
    for token in re.finditer(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|[{}]', source[start:]):
        if token[0] == "{":
            depth += 1
        elif token[0] == "}":
            depth -= 1
            if depth == 0:
                return source[start:start + token.end()]
    raise AssertionError("unclosed C++ block: " + anchor)


class CppExtractionTests(unittest.TestCase):
    def test_block_boundaries_are_independent_of_source_newlines(self):
        source = ('bool ready() {\n'
                  '  // An unmatched brace } in a comment must not end the block.\n'
                  '  auto work = []() { use("} and { are text"); };\n'
                  '  work();\n'
                  '}\n'
                  'void following() { observe_lifecycle(); }\n')
        for newline in ("\n", "\r\n", "\r"):
            with self.subTest(newline=newline):
                compact = compact_cpp(source.replace("\n", newline))
                ready = cpp_block(compact, "boolready()")
                self.assertEqual(ready, '{autowork=[](){use("}and{aretext");};work();}')
                self.assertNotIn("observe_lifecycle", ready)


class RuntimeConfigSourceContract(unittest.TestCase):
    def test_capture_terrain_culling_switch_reaches_the_shared_culler(self):
        client = ROOT / "src/luminumbra_client"

        def source(path):
            return compact_cpp((client / path).read_text(encoding="utf-8"))

        config = cpp_block(source("core/RuntimeScenarioConfig.cpp"),
                           "RuntimeScenarioConfigParseRuntimeScenarioConfig(")
        self.assertIn('config.terrain_culling=!HasCommandLineFlag(argc,argv,"--no-terrain-culling");',
                      config)
        self.assertIn("renderPipeline.set_terrain_culling(scenario_config.terrain_culling);",
                      self.client)
        setter = cpp_block(source("rendering/RenderPipeline.h"), "voidset_terrain_culling(")
        self.assertIn("m_hierarchicalCuller.enabled=enabled;", setter)
        pipeline = source("rendering/RenderPipeline.cpp")
        for submit in ("RenderPipeline::execute_stage_gbuffer(", "RenderPipeline::make_terrain_submitter("):
            with self.subTest(submit=submit):
                self.assertIn("m_hierarchicalCuller.CullHierarchical(", cpp_block(pipeline, submit))

    def test_capture_manifest_records_live_detector_inputs(self):
        manifest = compact_cpp((ROOT / "src/luminumbra_client/rendering/CaptureManifestLive.cpp")
                               .read_text(encoding="utf-8"))
        self.assertIn('{"terrain_culling",pipeline.terrain_culling_enabled()}', manifest)
        self.assertIn('{"precipitation_particles",std::uint64_t(pipeline.live_precipitation_particle_count())}',
                      manifest)

    def test_clock_authority_uses_registered_legacy_adapter(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        session = compact_cpp((ROOT / "src/luminumbra_common/world/GameSession.cpp")
                              .read_text(encoding="utf-8"))
        self.assertNotIn("world::WorldClock::from_metadata(", service)
        self.assertNotIn("clock.write_metadata(metadata)", service)
        self.assertIn("Persistence::WorldClockAuthority::ReadMetadata(metadata,clock,error)", service)
        self.assertIn("Persistence::WorldClockAuthority::WriteMetadata(clock,metadata)", service)
        fold = cpp_block(session, "GameSession::FoldClockIntoEcologyHash(")
        self.assertIn("AuthorityHashState::Capture(*this).FoldEcology(ecology_hash)", fold)
        capture = cpp_block(session, "AuthorityHashStateAuthorityHashState::Capture(")
        self.assertIn("Persistence::WorldClockAuthority::CanonicalBytes(session.GetWorldClock())",
                      capture)
        self.assertIn("Persistence::WorldClockAuthority::WriteMetadata(m_worldClock,metadata_json)", session)
        adapter = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldClockAuthority.h")
                              .read_text(encoding="utf-8"))
        self.assertIn("contributors.RegisterMetadata(adapter,kModuleId)", adapter)
        self.assertIn("modules.register_module(", adapter)
        self.assertIn("contributors.RestoreMetadata(modules,kRequiredModules,metadata,error)", adapter)
        self.assertIn("contributors.WriteMetadata(modules,kRequiredModules,metadata)", adapter)
        self.assertIn("contributors.LegacyCanonicalState(modules,kRequiredModules,kContributorId)", adapter)

    def test_clock_contributor_registration_stays_in_its_adapter(self):
        for relative in ("persistence/WorldSaveService.cpp", "world/GameSession.cpp",
                         "world/AuthorityHashState.cpp"):
            with self.subTest(source=relative):
                source = (ROOT / "src/luminumbra_common" / relative).read_text(encoding="utf-8")
                self.assertNotIn("WorldClockAuthorityAdapter", source)
        source = (ROOT / "src/luminumbra_common/persistence/WorldClockAuthorityAdapter.cpp").read_text(
            encoding="utf-8")
        for header in re.findall(r'^\s*#\s*include\s*["<]([^">]+)', source, re.MULTILINE):
            with self.subTest(header=header):
                self.assertNotRegex(header, r"(?:^|/)game/")
        self.assertIn("MakeWorldClockContributor(world::WorldClock&clock)", compact_cpp(source))
        authority = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldClockAuthority.h")
                                .read_text(encoding="utf-8"))
        self.assertIn("autoadapter=MakeWorldClockContributor(clock);", authority)
        self.assertIn("autoadapter=MakeWorldClockContributor(snapshot);", authority)
        self.assertIn("Register(*adapter,modules,contributors)", authority)

    def test_strict_numeric_input_sites_share_the_checked_parser(self):
        sites = {
            "core/RuntimeScenarioConfig.cpp": (
                "Core::ParseNumber(value,parsed)",
                "Core::ParseNumber(remaining.substr(0,comma),parsed[index])",
                'Core::ParseResolution(GetCommandLineOption(argc,argv,"--resolution",""),',
                "Core::ParseNumber(s,v)",
                'Core::ParseNumber(GetCommandLineOption(argc,argv,"--hang-watchdog-seconds","0"),watchdog_seconds)',
            ),
            "core/StrictNumeric.h": (
                "ParseNumber(dimensions.substr(0,x_pos),width)",
                "ParseNumber(dimensions.substr(x_pos+1),height)",
            ),
            "app/DebugOverlays.cpp": ("Core::ParseResolution(resos[rcur],width,height)",),
            "core/scenarios/PersistenceRoundtrip.cpp": (
                "!id_json.is_string()||!Core::ParseNumber(id_json.get_ref<conststd::string&>(),id)",
                'result.failure_reason="save_phase_chunk_ids_invalid";returnresult;',
            ),
            "core/TimelapseVista.h": ("Core::ParseNumber(text,parsed)",),
            "ui/components/common/Input.cpp": ("Core::ParseNumber(value,parsed)",),
            "ui/Rml_UIManager.cpp": ("Core::ParseNumber(v,st.tod)",
                                     "Core::ParseNumber(value,parsed)"),
            "rendering/RenderPipeline.cpp": ("Core::ParseNumber(*value,scale)",
                                              "Core::ParseNumber(*value,illumination)"),
            "rendering/passes/LightingPass.cpp": ("Core::ParseNumber(*value,wrap_floor)",),
            "debug/WorldGenViewer.cpp": ("Core::ParseNumber(m_seed_buf,m_seed)",),
            "main_client.cpp": (
                'ParseCommandLineFloat3Option(argc,argv,"--cam-pos")',
                "Luminumbra::Core::ParseNumber(volumetric_option,quality)",
                'ParseCommandLineFloatOption(argc,argv,"--cam-yaw")',
                'ParseCommandLineFloatOption(argc,argv,"--cam-pitch")',
                "Luminumbra::Core::ParseNumber(*settle_env,v)",
                'ParseCommandLineFloatOption(argc,argv,"--timelapse-daystep")',
                'ParseCommandLineFloatOption(argc,argv,"--timelapse-tod")',
                "Luminumbra::Core::ParseNumber(*value,scale)",
                "Luminumbra::Core::ParseNumber(*cq,cloud_quality)",
                "Luminumbra::Core::ParseNumber(*sq,ssao_quality)",
            ),
        }
        for relative, calls in sites.items():
            source = compact_cpp((ROOT / "src/luminumbra_client" / relative)
                                 .read_text(encoding="utf-8"))
            with self.subTest(source=relative):
                self.assertNotRegex(source, r"\b(?:std::)?(?:sto[ifd]|stoull|atoi|atof|strtof)\(")
                for call in calls:
                    self.assertIn(call, source)

    def test_strict_numeric_policies_and_volumetric_error_boundary(self):
        source = compact_cpp((ROOT / "src/luminumbra_client/main_client.cpp")
                             .read_text(encoding="utf-8"))
        boundary = cpp_block(source, "try{if(!volumetric_option.empty())")
        self.assertIn("if(!Luminumbra::Core::ParseNumber(volumetric_option,quality))"
                      'throwstd::invalid_argument("Invalidintegervaluefor--volumetric-quality:"+'
                      "volumetric_option);", boundary)
        self.assertIn(boundary + 'catch(conststd::invalid_argument&error){'
                      'LUMINUMBRA_CORE_ERROR("{}",error.what());return2;}', source)
        for policy in ("intv=0;Luminumbra::Core::ParseNumber(*settle_env,v);if(v>0)",
                       "floatscale=0.0f;Luminumbra::Core::ParseNumber(*value,scale);",
                       "cloud_quality=0;Luminumbra::Core::ParseNumber(*cq,cloud_quality);",
                       "ssao_quality=0;Luminumbra::Core::ParseNumber(*sq,ssao_quality);"):
            self.assertIn(policy, source)
        ui = compact_cpp((ROOT / "src/luminumbra_client/ui/Rml_UIManager.cpp")
                         .read_text(encoding="utf-8"))
        self.assertIn("st.tod=0.24f;Core::ParseNumber(v,st.tod);", ui)
        self.assertIn("floatparsed=fallback;Core::ParseNumber(value,parsed);returnparsed;", ui)

    def test_fixed_email_regex_has_one_immutable_cached_construction(self):
        source = compact_cpp((ROOT / "src/luminumbra_client/ui/components/common/Input.cpp")
                             .read_text(encoding="utf-8"))
        email = cpp_block(source, "caseType::Email:")
        self.assertEqual(email, '{staticconststd::regexemailPattern('
                         'R"([a-zA-Z0-9._%+-]+@[a-zA-Z0-9.-]+\\.[a-zA-Z]{2,})");'
                         'returnstd::regex_match(value,emailPattern);}')
        self.assertEqual(source.count("std::regexemailPattern("), 1)
        # Optional fields retain their existing empty-value exemption.
        self.assertIn("if(!m_required&&value.empty()){returntrue;}", source)

    @classmethod
    def setUpClass(cls):
        cls.client = compact_cpp((ROOT / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8"))
        backend = ROOT / "src/luminumbra_client/rendering/rhi/gl"
        cls.startup = compact_cpp((backend.parent / "Startup.cpp").read_text(encoding="utf-8"))
        cls.host = compact_cpp((backend / "WindowHost.cpp").read_text(encoding="utf-8"))
        cls.imgui = compact_cpp((backend / "ImGuiBackend.cpp").read_text(encoding="utf-8"))
        cls.runner = compact_cpp((ROOT / "src/luminumbra_server/ServerWorldRunner.cpp").read_text(encoding="utf-8"))
        cls.admission = compact_cpp((ROOT / "src/luminumbra_server/modes/ModeHelpers.cpp").read_text(encoding="utf-8"))

    def test_an_explicit_timelapse_start_time_reaches_the_frame_clock(self):
        # With a zero day step the frame loop used to drop an explicit start time.
        self.assertIn("if(Luminumbra::TimelapseVista::PinsTimeOfDay(g_app.capture.timelapse_frames,"
                      "g_app.capture.timelapse_daystep,g_app.capture.timelapse_moon,"
                      "g_app.capture.timelapse_tod_explicit)){"
                      "renderPipeline.set_time_of_day(g_app.capture.timelapse_tod);}", self.client)

    def test_capture_float_parse_failures_refuse_before_continuing(self):
        # Pin each strict helper's assignment and adjacent exception boundary.
        for variable, target, flag in (
                ("cp", "fixed_cam_pos", "--cam-pos"),
                ("cy", "fixed_cam_yaw", "--cam-yaw"),
                ("cpi", "fixed_cam_pitch", "--cam-pitch"),
                ("ds", "timelapse_daystep", "--timelapse-daystep"),
                ("t0", "timelapse_tod", "--timelapse-tod")):
            with self.subTest(flag=flag):
                helper = "ParseCommandLineFloat3Option" if variable == "cp" else "ParseCommandLineFloatOption"
                parse = f'try{{if(constauto{variable}={helper}(argc,argv,"{flag}"))'
                body = cpp_block(self.client, parse)
                assignment = ("g_app.capture.fixed_cam_pos=glm::vec3((*cp)[0],(*cp)[1],(*cp)[2]);"
                              "g_app.capture.fixed_cam=true;" if variable == "cp" else
                              f"g_app.capture.{target}=*{variable};")
                if variable == "t0":  # an explicit start time also holds with a zero day step
                    assignment += "g_app.capture.timelapse_tod_explicit=true;"
                self.assertEqual(cpp_block(body, "if("), "{" + assignment + "}")
                boundary = self.client[self.client.index(parse) + len("try") + len(body):]
                self.assertTrue(boundary.startswith("catch(conststd::invalid_argument&error){"))
                failure = cpp_block(boundary, "catch(")
                expected = compact_cpp(f'''
                    LUMINUMBRA_CORE_ERROR("Invalid {flag} value; refusing capture: {{}}", error.what());
                ''')
                if flag.startswith("--timelapse-"):
                    expected += ('if(capture_verdict){returnrefuse_verdict_run("invalid' +
                                 flag + 'value");}')
                self.assertEqual(failure, "{" + expected + "return2;}")
                self.assertNotIn("sscanf(", body + failure)
                self.assertNotIn("std::stof(", body + failure)

        helpers = compact_cpp((ROOT / "src/luminumbra_client/core/RuntimeScenarioConfig.cpp")
                              .read_text(encoding="utf-8"))
        for helper, parse in (
                ("ParseCommandLineFloatOption", "Core::ParseNumber(value,parsed)"),
                ("ParseCommandLineFloat3Option",
                 "Core::ParseNumber(remaining.substr(0,comma),parsed[index])")):
            with self.subTest(helper=helper):
                body = cpp_block(helpers, helper + "(")
                absent = "if(!HasCommandLineOption(argc,argv,flag))returnstd::nullopt;"
                operand = "GetCommandLineOption(argc,argv,flag,{})"
                self.assertIn(absent, body)
                self.assertLess(body.index(absent), body.index(operand))
                self.assertIn(parse, body)
                self.assertRegex(body, r'throwstd::invalid_argument\("[^"\n]+"\+flag\);')
                self.assertNotIn("sscanf(", body)
                self.assertNotIn("std::stof(", body)

    def test_weather_pin_is_recorded_only_after_capture_run_acceptance(self):
        source = self.client  # compact_cpp removes comments while preserving literal anchors.
        # Mask literals before counting calls, so diagnostics cannot impersonate code.
        code = re.sub(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
                      lambda match: ' '*len(match[0]), source)
        calls = list(re.finditer(r'\bset_weather_pin\(', code))
        self.assertEqual(len(calls), 1)
        pin_position = calls[0].start()
        for message in (
                'invalid --timelapse-daystep value', 'invalid --timelapse-tod value',
                '--verdict-out requires exactly one of timelapse or survey',
                '--timelapse-weather accepts only clear in a timelapse run',
                'frame limit exceeded (10000)'):
            with self.subTest(refusal=message):
                refusal = compact_cpp(f'return refuse_verdict_run("{message}");')
                self.assertEqual(source.count(refusal), 1)
                self.assertGreater(pin_position, source.index(refusal),
                                   'weather pin must follow every run-mode refusal')
        # Hardware admission (including framebuffer size) can refuse later; those
        # incomplete runs retain the accepted CLI weather label.
        guard = 'if(capture_verdict&&pin_clear_weather)'
        self.assertEqual(cpp_block(source, guard), '{capture_verdict->set_weather_pin(true);}')
        # The last refusal returns before the guarded setter; accepted time-lapses
        # then reach directory creation, and later incomplete runs retain the pin.
        accepted = compact_cpp('''
            return refuse_verdict_run("frame limit exceeded (10000)");
            }
            if (capture_verdict && pin_clear_weather) {
                capture_verdict->set_weather_pin(true);
            }
            if (g_app.capture.timelapse_frames > 0) {
        ''')
        self.assertIn(accepted, source)
        refusal_body = cpp_block(source, 'constautorefuse_verdict_run=')
        self.assertNotIn('set_weather_pin(', refusal_body)
        self.assertIn('g_app.capture.verdict=capture_verdict.get();', source)

    def test_preset_list_failures_have_process_bounded_diagnostics(self):
        body = cpp_block(self.client, "g_uiManager->SetWorldPresetList(")
        name_failure = cpp_block(body, "constautoreport_name_failure=")
        enumeration_failure = body[body.rindex("catch(...)"):]
        for failure in (name_failure, enumeration_failure):
            self.assertIn("staticstd::atomic_flagreported{};", failure)
            self.assertIn("if(!reported.test_and_set(std::memory_order_relaxed))"
                          "LUMINUMBRA_CORE_WARN(", failure)
        self.assertIn("catch(...){report_name_failure();}", body)
        read = body[body.index("if(Luminumbra::Persistence::ReadSavedJson("):]
        self.assertIn("else{report_name_failure();}", read)
        self.assertIn("out.emplace_back(name,stem);", body)
        self.assertTrue(body.endswith("returnout;}"))

    def test_archetype_parse_diagnostic_is_process_bounded(self):
        config = compact_cpp((ROOT / "src/luminumbra_client/core/RuntimeScenarioConfig.cpp")
                             .read_text(encoding="utf-8"))
        body = cpp_block(config, "if(config.skinned_albedo_texture.empty()&&"
                         "!config.creature_archetype.empty())")
        failure = cpp_block(body, "catch(...)")
        self.assertIn("staticstd::atomic_flagreported{};", failure)
        self.assertIn("if(!reported.test_and_set(std::memory_order_relaxed))"
                      "LUMINUMBRA_CORE_WARN(", failure)

    def test_moon_override_diagnostics_stay_in_one_time_initializers(self):
        for filename, initializer, variable, fallback in (
                ("rendering/passes/LightingPass.cpp", "staticconstfloats_moon_wrap_floor=",
                 "wrap_floor", "kMoonWrapFloor"),
                ("rendering/RenderPipeline.cpp", "staticconstfloats_moon_env=",
                 "illumination", "-1.0f")):
            with self.subTest(filename=filename):
                source = compact_cpp((ROOT / "src/luminumbra_client" / filename)
                                     .read_text(encoding="utf-8"))
                if variable == "wrap_floor":
                    self.assertIn("constexprfloatkMoonWrapFloor=0.09f;", source)
                body = cpp_block(source, initializer)
                self.assertIn(f"float{variable}={fallback};", body)
                checked_return = f"if(Core::ParseNumber(*value,{variable}))return{variable};"
                self.assertIn(checked_return, body)
                self.assertLess(body.index(checked_return), body.index("LUMINUMBRA_CORE_WARN("))
                self.assertTrue(body.endswith(f"return{fallback};}}"))

    def test_render_scale_startup_requires_a_complete_positive_override(self):
        source = compact_cpp((ROOT / "src/luminumbra_client/rendering/RenderPipeline.cpp")
                             .read_text(encoding="utf-8"))
        startup = cpp_block(source, "boolRenderPipeline::startup(")
        override = cpp_block(startup, 'if(constautovalue=Core::ReadEnvironment("LUMIN_RENDER_SCALE"))')
        self.assertEqual(override, "{floatscale=0.0f;"
                         "if(Core::ParseNumber(*value,scale)&&scale>0.0f)"
                         "m_render_scale=std::clamp(scale,0.5f,1.0f);}")

    def test_worldgen_seed_input_marks_preview_dirty_only_after_checked_assignment(self):
        source = compact_cpp((ROOT / "src/luminumbra_client/debug/WorldGenViewer.cpp")
                             .read_text(encoding="utf-8"))
        checked_input = ('if(ImGui::InputText("Seed",m_seed_buf,sizeof(m_seed_buf),'
                         'ImGuiInputTextFlags_CharsDecimal)&&Core::ParseNumber(m_seed_buf,m_seed))')
        self.assertEqual(cpp_block(source, checked_input), "{m_paramsChanged=true;}")

    def authority_capture_blocks(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        prefix = ("AuthorityCaptureResultCaptureAuthorityHashes(constWorldStreamingState&state,"
                  "std::optional<std::uint64_t>water_sim_cursor,")
        return (service,
                cpp_block(service, prefix + "conststd::optional<AuthorityRegionDigests>&regional_digests"),
                cpp_block(service, prefix + "constAuthorityRegionalInputs&regional"))

    def test_authority_capture_slots_keep_legacy_domains(self):
        service, capture, _ = self.authority_capture_blocks()
        regional = cpp_block(service, "boolNeedsRegionalAuthority(")
        self.assertEqual(regional, "{returnparts==AuthorityCaptureParts::All||"
                         "parts==AuthorityCaptureParts::Composite||"
                         "parts==AuthorityCaptureParts::Chunk;}")
        for expression in (
                "want_streamed?ComputeWorldStreamingStateHash(state,cursor,work):std::string()",
                "want_chunk?(regional_digests?HashAuthorityRegions(*regional_digests,cursor):streamed):std::string()",
                "sub=ComputeWorldStreamingStateSubHashes(state,cursor,requested,work);",
                "sub.entities=StableChecksum(entity_snapshot_json);",
                "ComposeCompositeWorldHash(chunk,runtime,want_sub?&sub.contributors:nullptr)"):
            self.assertIn(expression, capture)
        # The composite keeps the seven legacy slots; container state rides the contributor suffix.
        self.assertIn("ComposeWorldHash(chunk,runtime.wind,runtime.weather,runtime.aether,"
                      "runtime.scent,runtime.ecology,runtime.plant,contributors,named)", service)
        self.assertIn("parts==AuthorityCaptureParts::StreamedAndSubHashes", capture)
        fold = cpp_block(service, "std::stringHashAuthorityRegions(")
        self.assertEqual(service.count('"authoritative_chunks:v2:"'), 1)
        self.assertIn('"authoritative_chunks:v2:"+std::to_string(cursor)+":"', fold)
        self.assertIn("returnStableChecksum(projection);", fold)
        for field in ("wind", "weather", "aether", "aether_state"):
            self.assertIn("sub." + field + "=runtime." + field + ";", capture)
        header = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.h")
                             .read_text(encoding="utf-8"))
        self.assertEqual(cpp_block(header, "structAuthorityHashCapture"),
                         "{conststd::stringstreamed;conststd::stringchunk;"
                         "conststd::stringcomposite;constWorldStreamingStateSubHashessub;}")

    def test_authority_capture_refuses_before_publishing(self):
        service, capture, regional = self.authority_capture_blocks()
        for body in (capture, regional):
            self.assertIn("if(!water_sim_cursor.has_value()){return{"
                          "AuthorityCaptureStatus::MissingCursor,std::nullopt};}", body)
            self.assertIn("if(HasIncompleteAuthority(state.snapshot_chunks())){return{"
                          "AuthorityCaptureStatus::IncompleteOwner,std::nullopt};}", body)
            self.assertLess(body.index("AuthorityCaptureStatus::MissingCursor"),
                            body.index("HasIncompleteAuthority("))
        self.assertIn("if(!want_streamed&&!want_sub){return{"
                      "AuthorityCaptureStatus::PreparationRefused,std::nullopt};}", capture)
        self.assertIn("HasIncompleteAuthority(region.inputs.live)||"
                      "HasIncompleteAuthority(region.inputs.parked)", regional)
        self.assertLess(regional.index("HasIncompleteAuthority(region.inputs.parked)"),
                        regional.index("RegionDigestOperationoperation("))
        self.assertEqual(service.count("catch(conststd::exception&){return{"
                                       "AuthorityCaptureStatus::PreparationRefused,std::nullopt};}"), 2)
        incomplete = cpp_block(service, "boolHasIncompleteAuthority(")
        self.assertIn("chunk&&chunk->has_simulation_authority()&&"
                      "chunk->get_state()==ChunkState::Loading", incomplete)

    def test_authority_capture_skips_regional_preparation(self):
        _, _, regional = self.authority_capture_blocks()
        skip = cpp_block(regional, "if(!NeedsRegionalAuthority(parts))")
        self.assertEqual(skip, "{returnCaptureAuthorityHashes(state,water_sim_cursor,std::nullopt,"
                         "entity_snapshot_json,runtime,parts,requested,work);}")
        self.assertLess(regional.index(skip), regional.index("regional.regions"))
        self.assertLess(regional.index(skip), regional.index("RegionDigestOperationoperation("))

    def test_authority_capture_prepared_region_is_checked_and_released_in_loop(self):
        service, _, regional = self.authority_capture_blocks()
        loop = cpp_block(regional, "for(constauto&region:regional.regions){std::uint64_tdigest=0;")
        local = cpp_block(loop, "else")
        ordered = ("if(region.inputs.require_index!=regional.require_index){adjusted=region.inputs;"
                   "adjusted->require_index=regional.require_index;}",
                   "conststd::optional<PreparedRegionDigest>prepared="
                   "operation.prepare(region.key,adjusted?*adjusted:region.inputs);",
                   "if(!prepared.has_value()){return{AuthorityCaptureStatus::PreparationRefused,std::nullopt};}",
                   "digest=HashPreparedRegionDigest(*prepared);")
        positions = [local.index(expression) for expression in ordered]
        self.assertEqual(positions, sorted(positions))
        # One read-ownership scope spans index admission and the whole regional loop.
        guard = "constdetail::SnapshotReadOwnershipcapture_ownership;"
        self.assertEqual(regional.count(guard), 1)
        self.assertLess(regional.index(guard), regional.index("RegionDigestOperationoperation("))
        self.assertLess(regional.index(guard), regional.index(loop))
        self.assertNotIn("prepared", loop.replace(local, ""))
        self.assertNotIn("PreparedRegionDigest", regional.replace(local, ""))
        self.assertLess(loop.index(local), loop.index("projection.push_back({region.key,digest})"))
        for container in ("vector<PreparedRegionDigest", "vector<std::optional<PreparedRegionDigest"):
            self.assertNotIn(container, service)
        prepare = cpp_block(service, "PreparedRegionDigestRegionDigestOperation::prepare(")
        for field in ("ground_object_bytes", "field_page_bytes"):
            self.assertIn("prepared." + field + "=inputs." + field + ";", prepare)
        self.assertIn("returnPrepareRegionDigest(m_save_dir,key,inputs,&m_index);",
                      cpp_block(service, "PreparedRegionDigestRegionDigestOperation::PrepareChunks("))

    def test_authority_capture_regressions_are_registered(self):
        native = (ROOT / "test/persistence/world_open_refusal_test.cpp").read_text(encoding="utf-8")
        for name in ("PreparationKeepsLegacyPrecedenceAndRegionalFolds",
                     "PinsEveryLegacyOutputSlotAtZeroAndNonzeroCursor",
                     "RuntimeEntityCursorAndRegionalInputsSelectTheirLegacySlots",
                     "ChunkInputsKeepStreamedRegionalAndDiagnosticDomains",
                     "ChunkIdentityFeedsEveryLegacySlot",
                     "IncompleteLiveAndParkedOwnersRefuseBeforePublication",
                     "InvalidRegionalOrderKeysAndPartsRefuseWithoutCapture"):
            self.assertIn("TEST(AuthorityHashCapture, " + name + ")", native)
        self.assertIn("TEST_F(WorldOpenRefusal, "
                      "AuthorityCaptureSkipsRegionalReadsAndNeverPublishesRefusals)", native)
        for golden in ("da9fb1d4a463ef7d", "29b901a491f1be19"):
            self.assertIn('"' + golden + '"', native)
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("persistence/world_open_refusal_test.cpp", cmake)
        self.assertIn("gtest_discover_tests(${_lum_gtest_target}", cmake)

    def test_session_checked_capture_routes_legacy_slot_and_skips_unrequested_owners(self):
        session = compact_cpp((ROOT / "src/luminumbra_common/world/GameSession.cpp")
                              .read_text(encoding="utf-8"))
        chunk = cpp_block(session, "GameSession::ComputeChunkStateHash(")
        self.assertIn("CaptureAuthorityHashes({},Persistence::AuthorityCaptureParts::Chunk)", chunk)
        self.assertIn("returnresult.capture?result.capture->chunk:std::string();", chunk)
        capture = cpp_block(session, "GameSession::CaptureAuthorityHashes(")
        self.assertNotIn("authoritative_chunks:v2:", session)
        self.assertIn("CheckedWaterSimWindowCursor(m_waterSystem.get())", capture)
        self.assertIn("constboolwant_chunk=parts==AuthorityCaptureParts::All||"
                      "parts==AuthorityCaptureParts::Composite||parts==AuthorityCaptureParts::Chunk;",
                      capture)
        regional = cpp_block(capture, "if(m_activeRegionsEnabled&&want_chunk)")
        for work in ("authority_region_keys()", "operation.emplace(", "region_digest_inputs(",
                     "operation->prepare("):
            self.assertIn(work, regional)
            self.assertNotIn(work, capture.replace(regional, ""))
        self.assertNotIn("m_regionFault", capture)
        self.assertIn("if(!m_worldUsable||!IsSimulationTickBoundary())", capture)
        self.assertIn("returnPersistence::CaptureAuthorityHashes("
                      "state,cursor,projection,entity_snapshot_json,runtime,parts,requested,work);", capture)
        self.assertIn("LatchRegionFault(m_worldClock.tick(),error.what());"
                      "return{AuthorityCaptureStatus::PreparationRefused,std::nullopt};", capture)

    def test_network_checkpoint_uses_checked_streamed_capture_before_publication(self):
        driver = compact_cpp((ROOT / "src/luminumbra_client/core/scenarios/NetworkedSessionDriver.cpp")
                             .read_text(encoding="utf-8"))
        capture = cpp_block(driver, "voidNetSessionCaptureHashes(")
        request = ("ctx->session->CaptureAuthorityHashes(empty_entities,"
                  "Luminumbra::Persistence::AuthorityCaptureParts::StreamedAndSubHashes,"
                  "Luminumbra::Persistence::AuthoritySubHashMask::Terrain|"
                  "Luminumbra::Persistence::AuthoritySubHashMask::Water|"
                  "Luminumbra::Persistence::AuthoritySubHashMask::Entities)")
        self.assertIn(request, capture)
        refusal = cpp_block(capture, "if(!result.capture)")
        self.assertIn("throwLuminumbra::Persistence::AuthorityCaptureRefused();", refusal)
        self.assertLess(capture.index("if(!result.capture)"), capture.index("out."))
        for output, slot in (("world_hash", "streamed"), ("terrain", "sub.terrain"),
                             ("water", "sub.water"), ("entities", "sub.entities")):
            self.assertIn("out." + output + "=result.capture->" + slot + ";", capture)
        self.assertNotIn("snapshot_streamed_chunks", capture)
        artifact = cpp_block(driver, "NetworkedSessionDriver::WriteArtifact(")
        self.assertEqual(artifact.count("catch(constLuminumbra::Persistence::AuthorityCaptureRefused&)"), 2)

    def test_lockstep_refusal_records_merged_input_before_halting_without_hash_publication(self):
        lockstep = compact_cpp((ROOT / "src/luminumbra_common/net/LockstepSession.cpp")
                               .read_text(encoding="utf-8"))
        handshake = cpp_block(lockstep, "LockstepSession::Handshake(")
        self.assertIn("OpenReplayRecorder();if(m_status.desynced){returnfalse;}", handshake)
        boot = cpp_block(lockstep, "LockstepSession::OpenReplayRecorder(")
        self.assertLess(boot.index("m_hooks.capture_hashes(0,boot,m_hooks.user)"),
                        boot.index("m_replay->Open("))
        boot_refusal = cpp_block(boot, "catch(constPersistence::AuthorityCaptureRefused&)")
        self.assertIn("m_status.desynced=true;", boot_refusal)
        self.assertIn("returnfalse;", boot_refusal)
        tick = cpp_block(lockstep, "LockstepSession::PumpTick(")
        refused = cpp_block(tick, "catch(constPersistence::AuthorityCaptureRefused&)")
        order = ("RecordReplayTick(want,recorded_inputs,nullptr);",
                 "m_hooks.record_replay_tick(want,merged,nullptr,m_hooks.user);",
                 'EmitDesyncDump(want,"authority_capture");', "returnresult;")
        positions = [refused.index(value) for value in order]
        self.assertEqual(positions, sorted(positions))
        self.assertLess(tick.index(refused), tick.index("m_local_hashes[want]="))

    def test_session_and_lockstep_capture_regressions_are_registered(self):
        native = (ROOT / "test/persistence/world_open_refusal_test.cpp").read_text(encoding="utf-8")
        for name in ("SessionCaptureAndLockstepCheckpointKeepLegacyBytes",
                     "SessionCheckpointSkipsFailedRegionalReadsAndLatchedFaultIsHashable",
                     "SessionCaptureRefusesIncompleteParkedOwnerAtEveryActivationPhase",
                     "SessionCaptureRefusesMissingIncompleteAndInvalidInputs",
                     "LockstepRefusesBootAndTickCapturesBeforePublishingHashes"):
            self.assertIn("TEST_F(WorldOpenRefusal, " + name + ")", native)
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("persistence/world_open_refusal_test.cpp", cmake)
        self.assertIn("gtest_discover_tests(${_lum_gtest_target}", cmake)

    # Real UI/GL3 destruction needs a graphics context unavailable to the Python
    # CI job. Pin the production ownership and refusal order here instead.
    def test_pipeline_failure_destroys_ui_and_pass_owners_before_context(self):
        failure = cpp_block(self.client, "if(!graphics_ready||!renderPipeline.startup(")
        self.assertIn('runtime_state_recorder.capture("render_pipeline_startup_failed",', failure)
        self.assertIn("return!temporal_weather_ready||", failure)
        teardown = cpp_block(self.startup, "voidStartup::teardown_client(")
        # Check the actual dispatch order, independently of factory declaration order.
        stages = ("stop_submissions();", "m_factory.make_current();", "m_factory.release_ui();",
                  "m_factory.release_loading();", "m_factory.release_audio();",
                  "m_factory.retire_views();", "m_factory.release_menu();",
                  "m_factory.release_preview();", "m_factory.discard_samples();",
                  "m_factory.shutdown_renderer();", "m_factory.release_tools();",
                  "m_factory.detach_callbacks();", "m_factory.stop_imgui_renderer();",
                  "m_factory.stop_platform();", "m_factory.destroy_imgui();",
                  "finish_shutdown();", "m_factory.destroy_window();", "m_factory.terminate();")
        positions = [teardown.index(stage) for stage in stages]
        self.assertEqual(positions, sorted(positions))
        for hook, operation in (
                ("make_current", "window_host.make_current();"),
                ("release_ui", "g_uiManager->Shutdown();g_uiManager.reset();"),
                ("release_loading", "g_loading_visualizer->Shutdown();g_loading_visualizer.reset();"),
                ("release_audio", "audioManager->Shutdown();"),
                ("retire_views", "render_pipeline_owner->clear_offscreen_target();"),
                ("release_menu", "menuPreviewState.scene_image.release_scene_image();"),
                ("release_preview", "worldgenPreview.reset();"),
                ("discard_samples", "render_pipeline_owner->discard_gpu_pass_timing_presentation();"),
                ("shutdown_renderer", "render_pipeline_owner->shutdown();render_pipeline_owner.reset();"),
                ("release_tools", "developerConsole.Shutdown();worldGenViewer.reset();"),
                ("destroy_imgui", "ImGui::DestroyContext();"),
                ("release_session", "gameSession.reset();jobSystem.shutdown();"),
                ("destroy_window", "window_host.destroy_window();window=nullptr;"),
                ("terminate", "window_host.shutdown();")):
            self.assertIn(operation, cpp_block(self.client, "factory." + hook + "="))
        self.assertIn("factory.stop_imgui_renderer=Rhi::ImGuiBackend::shutdown_renderer;", self.client)
        self.assertIn("factory.stop_platform=Rhi::ImGuiBackend::shutdown_platform;", self.client)
        self.assertIn("ImGui_ImplOpenGL3_Shutdown();", cpp_block(self.imgui, "voidshutdown_renderer()"))
        self.assertIn("ImGui_ImplGlfw_Shutdown();", cpp_block(self.imgui, "voidshutdown_platform()"))
        shutdown = cpp_block(self.imgui, "voidshutdown(GLFWwindow*window)")
        self.assertLess(shutdown.index("shutdown_renderer();"), shutdown.index("shutdown_platform();"))
        self.assertIn("render_pipeline_owner=std::make_unique<"
                      "Luminumbra::Rendering::RenderPipeline>();"
                      "auto&renderPipeline=*render_pipeline_owner;", self.client)

        ui_header = compact_cpp((ROOT / "src/luminumbra_client/ui/Rml_UIManager.h")
                                .read_text(encoding="utf-8"))
        gl3_header = compact_cpp((ROOT / "src/luminumbra_client/ui/gl3/RmlUi_Renderer_GL3.h")
                                 .read_text(encoding="utf-8"))
        gl3_source = compact_cpp((ROOT / "src/luminumbra_client/ui/gl3/RmlUi_Renderer_GL3.cpp")
                                 .read_text(encoding="utf-8"))
        # The UI manager owns a final GL3 subclass (theme texture loading); the GL3
        # destructor below still runs when the manager releases it.
        self.assertIn("classGameRendererfinal:publicRenderInterface_GL3{", ui_header)
        self.assertIn("GameRendererm_renderInterface;", ui_header)
        self.assertIn("RenderLayerStackrender_layers{canvas};", gl3_header)
        gl3_destructor = cpp_block(gl3_source, "RenderInterface_GL3::~RenderInterface_GL3()")
        self.assertIn("ReleaseGeometry(fullscreen_quad_geometry);", gl3_destructor)
        self.assertIn("RmlGfx::Programsprograms;", gl3_header)
        programs = compact_cpp((ROOT / "src/luminumbra_client/rendering/rhi/gl/UiPrograms.cpp")
                               .read_text(encoding="utf-8"))
        self.assertIn("EnumArray<Program,ProgramId>programs{};", programs)
        layer_destructor = cpp_block(gl3_source, "RenderInterface_GL3::RenderLayerStack::~RenderLayerStack()")
        self.assertIn("DestroyFramebuffers();", layer_destructor)

    def test_partial_startup_and_repeated_cleanup_are_guarded(self):
        teardown = cpp_block(self.startup, "voidStartup::teardown_client(")
        self.assertTrue(teardown.startswith("{if(!m_owners.initialized)return;"))
        self.assertLess(teardown.index("std::exchange(m_owners,Owners{})"),
                        teardown.index("m_factory.make_current();"))
        for owner, release in (("ui", "release_ui"), ("loading", "release_loading"),
                               ("session", "release_audio"), ("renderer", "shutdown_renderer"),
                               ("window", "detach_callbacks"), ("imgui_renderer", "stop_imgui_renderer"),
                               ("platform", "stop_platform"), ("imgui", "destroy_imgui")):
            guard = "if(owners." + owner + ")"
            call = "m_factory." + release + "();"
            self.assertIn(guard, teardown)
            if guard + "{" in teardown:
                self.assertIn(call, cpp_block(teardown, guard))
            else:
                self.assertIn(guard + call, teardown)
        destroy = cpp_block(self.host, "WindowHost::destroy_window()")
        self.assertIn("if(m_window){glfwDestroyWindow(m_window);m_window=nullptr;}", destroy)
        shutdown = cpp_block(self.host, "WindowHost::shutdown()")
        self.assertIn("destroy_window();if(m_initialized)glfwTerminate();m_initialized=false;", shutdown)
        self.assertIn("if(m_window)glfwMakeContextCurrent(m_window);",
                      cpp_block(self.host, "WindowHost::make_current()"))
        self.assertIn("gladLoadGLLoader(", cpp_block(self.host, "WindowHost::load_graphics()"))
        detach = cpp_block(self.client, "factory.detach_callbacks=")
        for name in ("WindowClose", "Key", "Char", "MouseButton", "CursorPos", "Scroll",
                     "WindowFocus", "FramebufferSize", "WindowContentScale", "CursorEnter"):
            self.assertIn("glfwSet" + name + "Callback(window,nullptr);", detach)
        self.assertIn("glfwSetWindowUserPointer(window,nullptr);", detach)
        attempt = cpp_block(self.startup, "voidStartup::attempt(")
        stages = ("m_factory.load_graphics()", "m_factory.create_imgui()", "m_factory.start_platform()",
                  "m_owners.platform=true;", "m_factory.start_imgui_renderer()",
                  "m_owners.imgui_renderer=true;", "m_factory.prepare_session()",
                  "m_factory.start_ui()", "m_factory.start_renderer()", "m_factory.restore_input()")
        positions = [attempt.index(stage) for stage in stages]
        self.assertEqual(positions, sorted(positions))
        self.assertIn("if(!g_uiManager->GetContext())returnfalse;",
                      cpp_block(self.client, "factory.start_ui="))
        self.assertIn("if(g_uiManager&&g_uiManager->GetContext())g_uiManager->Shutdown();",
                      cpp_block(self.client, "factory.release_ui="))
        prepare = cpp_block(self.client, "factory.prepare_session=")
        self.assertIn("return2;", cpp_block(prepare, "if(!capture_size.empty()&&"))
        self.assertLess(prepare.index("if(!capture_size.empty()&&"), prepare.index("jobSystem.startup();"))

    def test_failed_shutdown_records_fail_the_exit_only_in_evidence_mode(self):
        progress = cpp_block(self.client, "if(incremental_shutdown_record&&"
                             "!runtime_state_recorder.write_shutdown_progress(")
        self.assertIn("LUMINUMBRA_CORE_ERROR(", progress)
        self.assertIn("if(exit_code==0)exit_code=1;", progress)
        armed = cpp_block(self.client, "if(incremental_shutdown_record){")
        initial = cpp_block(armed, "if(!runtime_state_recorder.write_shutdown_progress(")
        self.assertIn("if(exit_code==0)exit_code=1;", initial)
        # Normal play may run from a read-only package root: only the watchdog's evidence
        # record turns a failed final shutdown write into a nonzero exit.
        final = cpp_block(self.client, "if(!runtime_state_recorder.write_shutdown(")
        self.assertIn("LUMINUMBRA_CORE_ERROR(", final)
        self.assertIn("if(incremental_shutdown_record&&exit_code==0)exit_code=1;", final)
        self.assertNotIn("if(exit_code==0)exit_code=1;", final)

    def test_all_initialization_refusals_share_normal_teardown(self):
        # LUMIN_RHI and the saved setting choose; an unset request stays on OpenGL.
        self.assertIn('ReadEnvironment("LUMIN_RHI")', self.client)
        self.assertIn("startup.start(backend_request.backend);", self.client)
        self.assertIn("returnRhi::BackendRefusal(adapter).empty();", self.client)
        self.assertIn("factory.refusal=Rhi::BackendRefusal;", self.client)
        self.assertIn("returnboot.failures.back().exit_code;",
                      cpp_block(self.client, "if(!boot.effective)"))
        attempt = cpp_block(self.startup, "voidStartup::attempt(")
        for hook in ("select(adapter)", "initialize()", "create_window()", "load_graphics()",
                     "create_imgui()", "start_platform()", "start_imgui_renderer()", "start_ui()"):
            self.assertIn("if(!m_factory." + hook + ")returnfail(adapter,", attempt)
        for hook in ("inspect_adapter", "prepare_session", "start_renderer"):
            self.assertIn("if(constintcode=m_factory." + hook + "())returnfail(adapter,", attempt)
        self.assertIn("teardown_client();", cpp_block(self.startup, "voidStartup::fail("))
        # A contradictory capture size is refused before the factory acquires anything.
        capture = cpp_block(self.client, "if(scenario_config.active()||capture_verdict){")
        self.assertIn("--capture-size", capture)
        self.assertIn("returncode;", capture)
        self.assertLess(self.client.index(capture), self.client.index("startup.start("))
        surface = cpp_block(self.client, "if(!gameSession->GetWorldSystem()->EnsureSurfaceReadyNear(")
        self.assertIn("prepare_world_entry();startup.teardown_client();return2;", surface)
        normal = cpp_block(self.client, "teardown_client(mark_shutdown,")
        self.assertLess(normal.index("DrainWorldDressing("), normal.index("gameSession.reset();"))
        self.assertLess(normal.index("gameSession.reset();"), normal.index("jobSystem.shutdown();"))
        self.assertIn("runtime_state_recorder.write_shutdown(", normal)
        self.assertIn("hang_watchdog->stop();", normal)
        self.assertEqual(self.client.count("window_host.shutdown();"), 1)
        self.assertEqual(self.host.count("glfwDestroyWindow(m_window);"), 1)
        self.assertEqual(self.host.count("glfwTerminate();"), 1)
        self.assertIn("startup.teardown_client();returnplayed?0:2;", self.client)
        self.assertEqual(self.client.count("startup.teardown_client("), 3)

    def test_client_loads_runtime_defaults_before_explicit_override(self):
        load = ("g_systemConfig=luminumbra::core::SystemConfig::LoadFromRuntimeRoot("
                "root_dir,luminumbra::core::SystemConfig::DefaultUserOverlayPath());")
        self.assertIn(load, self.client)
        self.assertLess(self.client.index(load),
                        self.client.index("if(scenario_config.systems_config_override){"))
        override = "if(scenario_config.systems_config_override){"
        self.assertIn(override +
                      "g_systemConfig.ReplaceSystemsFrom(*scenario_config.systems_config_override);}",
                      self.client)
        self.assertNotIn("g_systemConfig=*scenario_config.systems_config_override;", self.client)
        # The game's layer comes last, except over an explicit configuration.
        package = ("autogame_package="
                   "Luminumbra::world::GameSession::ComposedPackage(root_dir);")
        self.assertLess(self.client.index(override), self.client.index(package))
        self.assertIn(package + "if(scenario_config.systems_config_override)"
                      "game_package.config.clear();", self.client)
        layer = "g_systemConfig.ApplyGamePackage(game_package.config,package_error)"
        applied = "gameSession->ApplySystemConfig(g_systemConfig);"
        folders = "gameSession->SetGamePackage(game_package,package_error)"
        self.assertLess(self.client.index(package), self.client.index(layer))
        self.assertLess(self.client.index(layer), self.client.index(applied))
        self.assertLess(self.client.index(applied), self.client.index(folders))
        self.assertLess(self.client.index(folders),
                        self.client.index("creatureSpecies.LoadFromDirectory("))
        self.assertNotIn('"creatures"/"species"', self.client)

    def test_server_boot_and_admission_share_root_loader(self):
        # Boot, replay description, admission and hello all register the game the same way.
        for source, calls in ((self.runner, ("m_session->RegisterComposedGame(m_config.root_path,",
                                             "session.RegisterComposedGame(config.root_path,")),
                              (self.admission, ("!session.RegisterComposedGame(root,",
                                                "identity_session.RegisterComposedGame(root,"))):
            for call in calls:
                self.assertEqual(source.count(call), 1, call)
            self.assertNotIn("LoadFromRuntimeRoot(", source)
            self.assertNotIn('"data/common/systems.json"', source)
        package = compact_cpp((ROOT / "src/luminumbra_common/game/ComposedPackage.cpp")
                              .read_text(encoding="utf-8"))
        self.assertIn("ApplySystemConfig(systems?*systems:luminumbra::core::"
                      "SystemConfig::LoadFromRuntimeRoot(runtime_root));"
                      "returnSetGamePackage(package,error);", package)
        self.assertIn("if(systems)package.config.clear();", package)

    def test_replay_admission_freezes_runtime_defaults_before_identity_matching(self):
        replay = self.admission[self.admission.index("ReplayRunnerConfigFrom("):]
        load = "identity_session.RegisterComposedGame(root,"
        freeze = "config.systems_config_override=identity_session.AppliedSystemConfig();"
        self.assertIn(load, replay)
        self.assertLess(replay.index(load), replay.index(freeze))
        self.assertLess(replay.index(freeze),
                        replay.index("identity_session.SetFiniteHydrologyEnabled("))
        self.assertNotIn("SystemConfig::LoadFromFile(", replay)

    FORWARDING = ("m_impl->host_session->ApplySystemConfig("
                  "client_session->AppliedSystemConfig());")

    def assert_host_receives_client_configuration(self, driver):
        begin = cpp_block(driver, "boolNetworkedSessionDriver::Begin(")
        self.assertEqual(begin.count(self.FORWARDING), 1)
        # The host world is created from the forwarded configuration, never before it, and the
        # runtime defaults are not a substitute for the client's effective settings.
        self.assertLess(begin.index(self.FORWARDING),
                        begin.index("m_impl->host_session->CreateWorld("))
        folders = "SetGamePackage({.config={},.content_roots=client_session->ContentRoots()},"
        self.assertEqual(begin.count(folders), 1)
        self.assertLess(begin.index(self.FORWARDING), begin.index(folders))
        self.assertLess(begin.index(folders), begin.index("m_impl->host_session->CreateWorld("))
        self.assertNotIn("LoadFromRuntimeRoot", begin)
        self.assertNotIn("systems_config_override", begin)
        self.assertNotIn('"data/common/systems.json"', begin)
        self.assertNotIn("SystemConfig::LoadFromFile(", begin)

    def test_scenario_host_receives_the_clients_effective_configuration(self):
        driver = compact_cpp((ROOT / "src/luminumbra_client/core/scenarios/NetworkedSessionDriver.cpp")
                             .read_text(encoding="utf-8"))
        driver = driver.replace("bool NetworkedSessionDriver::Begin(",
                                "boolNetworkedSessionDriver::Begin(")
        self.assert_host_receives_client_configuration(driver)
        mutations = (
            driver.replace(self.FORWARDING, ""),
            driver.replace(self.FORWARDING,
                           "m_impl->host_session->ApplySystemConfig("
                           "luminumbra::core::SystemConfig::LoadFromRuntimeRoot("
                           "config.root_path));"),
            driver.replace(self.FORWARDING, "m_impl->host_session->ApplySystemConfig("
                                            "luminumbra::core::SystemConfig::Defaults());"),
            # Forwarding after the host world exists is too late to select its recipe.
            driver.replace(self.FORWARDING, "").replace(
                "m_impl->host_session->LoadWorldState()",
                self.FORWARDING + "m_impl->host_session->LoadWorldState()", 1),
        )
        for mutated in mutations:
            with self.assertRaises(AssertionError):
                self.assert_host_receives_client_configuration(mutated)
        harness = compact_cpp((ROOT / "src/luminumbra_client/core/RuntimeScenarioHarness.h")
                              .read_text(encoding="utf-8"))
        drive = compact_cpp((ROOT / "src/luminumbra_client/core/ScenarioRunnerDrive.cpp")
                            .read_text(encoding="utf-8"))
        self.assertNotIn("systems_config_override",
                         cpp_block(harness, "classNetworkedSessionDriver{"))
        self.assertNotIn("net_cfg.systems_config_override", drive)

    def test_forwarding_regression_drives_production_setup_with_params_overrides(self):
        source = (ROOT / "test/performance/runtime_world_visual_validation_test.cpp").read_text(
            encoding="utf-8")
        anchor = ("TEST(NetworkedSessionDriverTest, "
                  "ForwardsEffectiveConfigurationToHostThroughProductionSetup)")
        body = cpp_block(source, anchor)
        fixture = body[body.index('R"({'):body.index(')");')]
        self.assertRegex(fixture, r'"active_regions"\s*:\s*\{\s*"enabled"\s*:\s*true')
        sim = __import__("json").loads(fixture[len('R"('):])["sim"]
        tuned = 0
        for name, block in sim.items():
            # SystemConfig reads tuning only inside params; a sibling of enabled is ignored.
            self.assertEqual(set(block) - {"enabled", "params"}, set(), name)
            tuned += bool(block.get("params"))
        self.assertGreaterEqual(tuned, 2)
        # The production setup path, with no replacement hooks and no direct config seam.
        self.assertIn("driver.Begin(&client, config)", body)
        self.assertIn("driver.StepAgreedTick()", body)
        self.assertIn("config.hash_cadence_ticks = 1;", body)
        self.assertIn("client.ApplySystemConfig(effective);", body)
        self.assertNotIn("systems_config_override", body)
        for hook in ("capture_hashes", "LockstepHooks", "apply_and_step", "hooks_template"):
            self.assertNotIn(hook, body)
        self.assertIn("ASSERT_NE(client.SystemConfigIdentity(), baseline.SystemConfigIdentity());",
                      body)
        self.assertIn('EXPECT_TRUE(artifact.at("in_sync_every_cadence").get<bool>());', body)
        self.assertIn('artifact.at("host").at("world_hash"), artifact.at("client").at("world_hash")',
                      body)
        self.assertNotIn("config.systems_config_override", source)

    def test_ui_watchers_use_runtime_root(self):
        for extension in ("rml", "rcss"):
            self.assertIn('uiHotReload.WatchDirectory(root_dir/"data/ui","' +
                          extension + '");', self.client)
            self.assertNotIn('uiHotReload.WatchDirectory("data/ui","' + extension + '");',
                             self.client)

    def test_creation_validates_selected_dependencies_before_adoption(self):
        # Source ordering also covers asynchronous and transient creation.
        source = compact_cpp((ROOT / "src/luminumbra_common/world/GameSession.cpp")
                             .read_text(encoding="utf-8"))
        preparation = source.split("GameSession::PrepareWorldCreation(", 1)[1].split(
            "boolGameSession::CreateWorldInternal(", 1)[0]
        self.assertNotIn("ValidateWorldConfig(", preparation)
        self.assertIn("ValidateWorldConfigInputs(options.root_path,worldType,"
                      "options.required_assets)", preparation)
        # The distant policy loader wraps the preset load so both share one parse.
        self.assertEqual(preparation.count("DistantPolicy::LoadSessionPreset("), 1)
        self.assertLess(preparation.index("ResolveEffectivePreset(resolved,presetUse)"),
                        preparation.index("LoadSessionPreset(resolved,"))
        self.assertLess(preparation.index("if(!preset.ok)"),
                        preparation.index("prepared->ready=true"))
        self.assertNotIn("create_director", preparation)
        self.assertNotIn("ResetWorldSystems(", preparation)
        named = source.split("GameSession::ValidateWorldConfig(", 1)[1].split(
            "boolGameSession::CreateWorld(", 1)[0]
        self.assertIn("ValidateWorldConfigInputs(root_path,worldType,required_assets)", named)
        self.assertIn("LoadTerrainPreset(result.preset_path,RuntimeRoot(root_path)/"
                      '"data",content_roots,stop)', named)

    def test_preset_rename_refuses_occupied_targets_before_publication(self):
        writer = compact_cpp((ROOT / "src/luminumbra_client/world/WorldgenOverride.cpp")
                             .read_text(encoding="utf-8"))
        self.assertIn("Luminumbra::Client::RenameUserPreset(src,dst,newDisplayName)", self.client)
        self.assertIn("WorldSaveService::rename_file_durably("
                      "source,destination,original,serialized)", writer)
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        rename = service[service.index("boolWorldSaveService::rename_file_durably("):]
        rename = rename[:rename.index("boolWorldSaveService::remove_file_and_staging(")]
        self.assertIn("{constSaveGuardguard;", rename)
        self.assertLess(rename.index("contents!=expected_bytes"),
                        rename.index("ReclaimAbandonedStaging(destination)"))
        self.assertLess(rename.index("PublicationFilesystem::equivalent(source,destination,error)"),
                        rename.index("WriteFileDurably(destination,bytes,destination,errors,&published_identity)"))
        self.assertIn('AddError(errors,"renamedestinationisoccupiedorcannotbeinspected");'
                      'returnfalse;', rename)
        self.assertLess(rename.index("publication.Publish(errors)"),
                        rename.rindex("PublicationFilesystem::remove(source,error)"))
        self.assertLess(rename.rindex("PublicationFilesystem::remove(source,error)"),
                        rename.index("publication.Commit()"))
        self.assertIn("returnFlushRemovalDirectory(source,errors);", rename)
        self.assertIn("PublicationFilesystem::create_hard_link(destination,candidate,error)", rename)
        self.assertIn("MatchesFileIdentity(destination,published_identity)", rename)
        self.assertIn("ReplaceRegionFileAtomically(backup,destination,errors)", rename)

    def test_no_replace_publication_is_atomic_on_both_platforms(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        publish = service[service.index("classNewFilePublication{"):]
        publish = publish[:publish.index("boolCompressPayload(")]
        self.assertIn("CreatedWorldArtifacts::publish_bound_file(m_temp,m_destination,m_descriptor)", publish)
        self.assertIn("CreatedWorldArtifacts::remove_bound_entry(m_destination,m_descriptor,false)", publish)
        self.assertIn("Detail::WindowsPublishWithoutReplacement(std::exchange(m_handle,INVALID_HANDLE_VALUE),"
                      "m_temp,m_destination,GENERIC_WRITE|DELETE|FILE_READ_ATTRIBUTES)", publish)
        self.assertIn("Detail::FlushSavedFile(m_handle)", publish)
        journal = compact_cpp((ROOT / "src/luminumbra_common/persistence/CreatedWorldArtifacts.h")
                              .read_text(encoding="utf-8"))
        self.assertIn("::CreateHardLinkW(Filesystem::NativeFilePath(bound_destination).c_str(),Filesystem::NativeFilePath(original_name).c_str(),nullptr)",
                      journal)
        self.assertIn("link->ReplaceIfExists=FALSE", journal)
        self.assertIn("WindowsVacantPublicationNameError(bound_destination)", journal)
        self.assertIn("WindowsPublicationLinkCount(original.get())!=2", journal)
        self.assertIn("WindowsPublicationLinkCount(linked.get())!=1", journal)
        self.assertNotIn("FileRenameInfo", journal)
        self.assertNotIn("::MoveFileExW(", publish)
        self.assertNotIn("MOVEFILE_REPLACE_EXISTING", publish)
        self.assertNotIn("std::rename(", publish)
        publication = journal[journal.index("voidpublish_posix("):journal.index("voidcreate_owned_directory(")]
        self.assertIn("::fstatat(quarantine.directory(),quarantine.entry(),&info,AT_SYMLINK_NOFOLLOW)", publication)
        self.assertIn("moved!=source.identity", publication)
        self.assertIn("quarantine.directory(),quarantine.entry(),target_parent.get(),target_name.c_str()", publication)
        self.assertIn("Detail::RenameWithoutReplacement(", publication)
        self.assertIn("m_published&&!m_committed", publish)
        self.assertIn("::SetFileInformationByHandle(m_handle,FileDispositionInfo,", publish)
        self.assertIn("returnFlushRemovalDirectory(m_destination,errors);", publish)

    def test_every_replacement_flushes_ancestor_entries_before_publication(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        parts = service.split("boolReplaceRegionFileAtomically(")[1:]
        self.assertEqual(len(parts), 2)
        for implementation, syscall in zip(parts, ("::GetFileAttributesW(", "std::rename(")):
            self.assertLess(implementation.index("if(!FlushAncestorEntries(destination,errors))"),
                            implementation.index(syscall))
        remove = service[service.index("boolWorldSaveService::remove_file_and_staging("):]
        self.assertIn("returnFlushRemovalDirectory(destination,errors);", remove)
        flush = service[service.index("boolFlushRemovalDirectory(",
                                      service.index("boolFlushRemovalDirectory(") + 1):]
        self.assertIn("return!exists||FlushDirectoryEntry(parent,errors);", flush)

    def test_explicit_config_reader_checks_original_bytes_before_replacing_snapshot(self):
        source = compact_cpp((ROOT / "src/luminumbra_common/core/SystemConfig.cpp")
                             .read_text(encoding="utf-8"))
        reader = source.split("boolSystemConfig::TryLoadFromFile(", 1)[1].split(
            "voidSystemConfig::ReplaceSystemsFrom(", 1)[0]
        self.assertIn("std::ifstreamfile(path,std::ios::binary);", reader)
        self.assertIn("constautobytes=buffer.str();", reader)
        self.assertIn("CheckSettingsBytes(bytes);", reader)
        self.assertIn("constautodocument=nlohmann::json::parse(bytes);", reader)
        self.assertLess(reader.index("CheckSettingsBytes(bytes)"),
                        reader.index("nlohmann::json::parse(bytes)"))
        self.assertLess(reader.index("nlohmann::json::parse(bytes)"),
                        reader.index("config.ReplaceSystemsFrom("))
        guard = source.split("voidCheckSettingsBytes(", 1)[1].split(
            "nlohmann::jsonParseSettingsJson(", 1)[0]
        self.assertIn("json_text.find('\\0')", guard)
        self.assertIn("if(nul!=std::string::npos)throw", guard)
        parser = source.split("nlohmann::jsonParseSettingsJson(", 1)[1].split(
            "voidParseUserSection(", 1)[0]
        self.assertLess(parser.index("CheckSettingsBytes(json_text);"),
                        parser.index("nlohmann::json::parse(text)"))

    def test_config_io_retains_native_paths(self):
        header = compact_cpp((ROOT / "src/luminumbra_common/core/SystemConfig.h")
                             .read_text(encoding="utf-8"))
        source = compact_cpp((ROOT / "src/luminumbra_common/core/SystemConfig.cpp")
                             .read_text(encoding="utf-8"))
        for name, argument in (("LoadFromFile", "path"), ("TryLoadFromFile", "path"),
                               ("SaveUserOverlay", "path"), ("LoadLayered", "defaults_path")):
            self.assertIn(name + "(conststd::filesystem::path&" + argument, header)
            self.assertIn("SystemConfig::" + name + "(conststd::filesystem::path&" + argument,
                          source)
        self.assertIn('returnLoadLayered(root/"data/common/systems.json",overlay_path);', source)
        self.assertNotIn("LoadLayered(Luminumbra::Filesystem::GenericPathString(", source)
        self.assertIn("std::ifstreamfile(path,std::ios::binary);", source)
        self.assertIn("std::ifstreamoverlay(overlay_path,std::ios::binary);", source)
        self.assertIn('UserDirectory(L"APPDATA")', source)
        self.assertIn("::GetEnvironmentVariableW(name,value.data(),required)", source)
        service = (ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp").read_text(
            encoding="utf-8")
        self.assertNotIn(".string()", service)
        watcher = compact_cpp((ROOT / "src/luminumbra_client/ui/core/UIHotReload.cpp")
                              .read_text(encoding="utf-8"))
        self.assertIn("WatchDirectory(conststd::filesystem::path&directoryPath", watcher)
        self.assertIn("constautopath=entry.path();", watcher)
        self.assertNotIn("entry.path().string()", watcher)

    def test_saver_consent_is_bound_to_confirmed_name(self):
        ui = compact_cpp((ROOT / "src/luminumbra_client/ui/Rml_UIManager.cpp")
                         .read_text(encoding="utf-8"))
        start = ui.index('if(auto*confirm=document->GetElementById("confirm_overwrite_btn"))')
        confirm = ui[start:ui.index('if(auto*cancel=', start)]
        self.assertIn("if(!m_pendingPresetOverwrite)return;", confirm)
        self.assertIn("conststd::stringname=*m_pendingPresetOverwrite;", confirm)
        self.assertIn("CommitSavePreset(document,name,true)", confirm)
        self.assertNotIn("ReadFormControlValue", confirm)
        self.assertIn("m_worldPresetSaver(name,baseType,CollectWorldGenParams(document),"
                      "overwrite_confirmed)", ui)
        self.assertIn("overwrite_confirmed?Writer::write_file_durably(destination,bytes):"
                      "Writer::create_file_durably(destination,bytes)", self.client)

    def test_preset_and_settings_writers_use_checked_atomic_publication(self):
        start = self.client.index("g_uiManager->SetWorldPresetSaver(")
        end = self.client.index("g_uiManager->SetWorldPresetList(", start)
        self.assertIn("Writer::write_file_durably(", self.client[start:end])
        self.assertIn("Writer::create_file_durably(", self.client[start:end])
        self.assertNotIn("std::ofstream", self.client[start:end])
        self.assertLess(self.client[start:end].index("ReadSavedJson("),
                        self.client[start:end].index("Writer::write_file_durably("))
        settings = compact_cpp((ROOT / "src/luminumbra_common/core/SystemConfig.cpp")
                               .read_text(encoding="utf-8"))
        save = settings[settings.index("boolSystemConfig::SaveUserOverlay("):]
        self.assertIn("WorldSaveService::write_file_durably(path,serialized)", save)

    def test_saved_preset_consumers_share_admission_before_recursive_work(self):
        for start_name, end_name, output in (
                ("g_uiManager->SetWorldParamGetter(", "g_uiManager->SetWorldPresetSaver(",
                 "ResolveTerrainPresetDefaults(j)"),
                ("g_uiManager->SetWorldPresetSaver(", "g_uiManager->SetWorldPresetList(",
                 "BuildKnobResolvedPreset(base,params)"),
                ("g_uiManager->SetWorldPresetList(", "g_uiManager->SetWorldPresetExists(",
                 'j.value("name",stem)')):
            start = self.client.index(start_name)
            body = self.client[start:self.client.index(end_name, start)]
            self.assertLess(body.index("ReadSavedJson("), body.index(output))
            self.assertIn("SavedInputLimits::kPresetBytes", body)
            self.assertNotIn("std::ifstream", body)
        start = self.client.index("g_uiManager->SetWorldPresetSaver(")
        saver = self.client[start:self.client.index("g_uiManager->SetWorldPresetList(", start)]
        self.assertLess(saver.index("displayName.size()>"), saver.index('saved["name"]=displayName'))
        self.assertLess(saver.index("BoundedJsonDump("), saver.index("Writer::write_file_durably("))
        self.assertIn("nlohmann::json::parse(saved.preset_json)", self.client)
        self.assertNotIn("std::ifstreaminput(saved.preset_path", self.client)
        menu = compact_cpp((ROOT / "src/luminumbra_client/app/MenuScreens.cpp").read_text(encoding="utf-8"))
        self.assertLess(menu.index("ReadSavedJson("), menu.index("BuildKnobResolvedPreset(base,"))
        preset = compact_cpp((ROOT / "src/luminumbra_client/world/WorldgenOverride.cpp").read_text(encoding="utf-8"))
        rename = preset[preset.index("boolRenameUserPreset("):preset.index("CustomPresetResultBuildCustomPreset(")]
        self.assertLess(rename.index("display_name.size()>"), rename.index('preset["name"]=display_name'))
        self.assertLess(rename.index("JsonDepthAllowed(original)"), rename.index("json::parse(original)"))
        self.assertLess(rename.index("BoundedJsonDump("), rename.index("rename_file_durably("))
        admission = self.admission[:self.admission.index("HelloMsgRuntimeHelloFrom(")]
        self.assertLess(admission.index("JsonDepthAllowed(bytes)"), admission.index("json::parse(bytes"))
        self.assertIn("ReadSavedJson(", admission)
        self.assertEqual(self.admission.count("!ReadPresetInput(options,"), 2)
        trace = compact_cpp((ROOT / "src/luminumbra_common/replay/RegionScheduleTrace.cpp").read_text(encoding="utf-8"))
        self.assertIn("ReadSavedJson(path,kMaxTraceBytes,value,missing,false)", trace)
        self.assertLess(trace.index("BoundedJsonDump("), trace.index("ReplacementOutputFileoutput(path)"))

    def test_replay_pair_publication_and_reader_share_recovery_guard(self):
        mode = compact_cpp((ROOT / "src/luminumbra_server/modes/Replay.cpp").read_text(encoding="utf-8"))
        record = cpp_block(mode, "intRunRecord(")
        self.assertIn("writer.Finalize(executed,trace)", record)
        self.assertNotIn("WriteRegionScheduleTrace(", record)
        self.assertNotIn("fs::remove(companion", record)
        playback = cpp_block(mode, "intRunReplay(")
        self.assertLess(playback.index("ReplayPairReadGuard>"), playback.index("ReadReplay("))
        self.assertLess(playback.index("ReadRegionScheduleTrace("), playback.index("pair_guard.reset()"))
        stream = compact_cpp((ROOT / "src/luminumbra_common/replay/ReplayStream.cpp").read_text(encoding="utf-8"))
        self.assertIn("paired?output.commit_with_companion(trace_bytes):output.commit()", stream)

    def test_replay_output_staging_has_a_fixed_stem_and_journals_before_pair_changes(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp").read_text(encoding="utf-8"))
        constructor = cpp_block(service, "ReplacementOutputFile::ReplacementOutputFile(")
        self.assertIn('NextLedgerTempPath(output_path.parent_path()/".output")', constructor)
        self.assertNotIn("NextLedgerTempPath(output_path)", constructor)
        pair = cpp_block(service, "boolReplacementOutputFile::commit_with_companion(")
        self.assertLess(pair.index("!journal.commit()"), pair.index("!trace->publish()"))
        self.assertLess(pair.index("!trace->publish()"), pair.index("!publish()"))
        self.assertIn("RecoverReplayPair(directory)", pair)
        recovery = cpp_block(service, "boolRecoverReplayPair(")
        self.assertIn("installed==incoming", recovery)
        self.assertIn("installed==previous", recovery)
        self.assertIn('header["undo_bytes"]', recovery)
        self.assertIn('header["undo_checksum"]', recovery)

    def test_overlay_failure_regression_reaches_the_owned_staging_writer(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        start = service.index("boolWriteFileDurably(", service.index("boolWriteFileDurably(") + 1)
        write = service[start:service.index("boolWorldSaveService::write_file_durably(", start)]
        interrupt = "InterruptBeforeRegionReplaceForTesting().exchange(false,std::memory_order_acq_rel)"
        self.assertLess(write.index("WriteDurableRegionTemp(staging,bytes,temp_path,errors,artifacts)"),
                        write.index(interrupt))
        self.assertLess(write.index(interrupt), write.index("ReplaceMember("))
        interrupted = write[write.index(interrupt):write.index("ReplaceMember(")]
        self.assertIn("RemoveTemporaryFile(temp_path,artifacts);", interrupted)
        self.assertIn("returnfalse;", interrupted)
        fixture = compact_cpp((ROOT / "test/common/GraphicsPresets_test.cpp")
                              .read_text(encoding="utf-8"))
        start = fixture.index("TEST(GraphicsPresets,SaveFailuresPreserveExistingFileAndCleanTemporaryOutput)")
        failure = fixture[start:fixture.index("TEST(GraphicsPresets,EveryPreset", start)]
        self.assertIn("constOverlayWriteResetreset;", failure)
        armed = failure.index("set_interrupt_before_region_replace_for_testing(true)")
        refused = failure.index("EXPECT_FALSE(config.SaveUserOverlay(", armed)
        disarmed = failure.index("set_interrupt_before_region_replace_for_testing(false)", refused)
        self.assertLess(armed, refused)
        self.assertLess(refused, disarmed)
        self.assertIn("EXPECT_EQ(ReadText(file.Path()),original);", failure[disarmed:])
        self.assertIn("ASSERT_TRUE(config.SaveUserOverlay(file.Path()));", failure[disarmed:])
        self.assertIn("ExpectNoOverlayStaging(file.Path());", failure[disarmed:])
        self.assertIn('prefix+=".tmp.";', fixture)
        self.assertIn("entry.path().filename().native().find(prefix.native())", fixture)

    def test_ledger_staging_requires_persistent_matching_ownership(self):
        source = (ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp").read_text(encoding="utf-8")
        service = compact_cpp(source)
        cleanup = service[service.index("std::size_tReclaimAbandonedStaging("):]
        cleanup = cleanup[:cleanup.index("#ifdefined(_WIN32)")]
        self.assertIn('if(StagingNameEquals(destination.filename(),"active-regions.arl"))', cleanup)
        self.assertIn('elseif(ReclaimOwnedLedgerStaging(entry_path))', cleanup)
        self.assertLess(cleanup.index('StagingNameEquals(destination.filename(),"active-regions.arl")'),
                        cleanup.index('StagingFileabandoned(entry_path,StagingFile::Mode::Inspect)'))
        self.assertIn("abandoned.identity(identity)&&abandoned.remove_bound()", cleanup)
        owned = service[service.index("boolReclaimOwnedLedgerStaging("):service.index("std::filesystem::pathNextLedgerTempPath(")]
        self.assertLess(owned.index("ValidStagingOwnership(staging,payload,record)"),
                        owned.index("payload.remove()"))
        self.assertLess(owned.index("payload.remove()"), owned.index("record.remove()"))
        validator = service[service.index("boolValidStagingOwnership("):service.index("boolReclaimOwnedLedgerStaging(")]
        for proof in ("payload.matches_name()", "record.matches_name()",
                      "directory.identity(world_identity,true)", "payload.identity(staging_identity)",
                      "record.identity(instance_identity)", "record.read_record(recorded)"):
            self.assertIn(proof, validator)
        self.assertIn("if(expected.empty())returnrefuse(", validator)
        self.assertIn("if(recorded!=expected)returnrefuse(", validator)
        encoder = service[service.index("std::stringStagingOwnershipBytes("):service.index("boolValidStagingOwnership(")]
        for field in ("world_identity[index]", "staging_identity", "instance_identity[index]",
                      "bytes+=name;", "bytes+=instance;", "AppendU64(bytes,checksum)"):
            self.assertIn(field, encoder)
        self.assertIn('"AROWN001"', encoder)
        native = service[service.index("classStagingFile{"):service.index("std::filesystem::pathOwnershipPath(")]
        for required in ("O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC", "::fstat(m_descriptor,&info)",
                         "FILE_FLAG_OPEN_REPARSE_POINT", "::GetFileInformationByHandle(m_handle,&info)",
                         "Detail::WindowsDisposeLink(retiring)", "ReadFileIdentity(path,named)",
                         "std::uint64_tmaximum=512", "current[5]>maximum", "current[5]>bytes.max_size()",
                         "Detail::FlushSavedFile(m_handle)", "SyncSavedFile(m_descriptor)"):
            self.assertIn(required, native)
        self.assertLess(native.index("current[5]>maximum"), native.index("bytes.assign("))
        identity = service[service.index("boolReadFileIdentity("):service.index("boolSameFileIdentity(")]
        self.assertIn("::lstat(path.c_str(),&information)", identity)

    def test_ledger_orphan_cleanup_validates_proof_and_absence_before_verified_removal(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        cleanup = service[service.index("std::size_tReclaimAbandonedStaging("):]
        self.assertIn('if(StagingNameEquals(entry_path.extension(),".owner"))', cleanup)
        self.assertIn('staging.replace_extension();if(ReclaimOrphanedLedgerStaging(staging))', cleanup)
        validator = service[service.index("boolValidOrphanedStagingOwnership("):
                            service.index("boolStagingPathMissing(")]
        for proof in ("record.matches_name()", "directory.identity(world_identity,true)",
                      "record.identity(instance_identity)", "record.read_record(recorded)",
                      "StagingOwnershipBytes(staging,world_identity,staging_identity,instance_identity)",
                      "if(expected.empty()||recorded!=expected)returnfalse;"):
            self.assertIn(proof, validator)
        self.assertLess(validator.index('recorded.size()<'), validator.index('ReadU64('))
        missing = service[service.index("boolStagingPathMissing("):
                          service.index("boolReclaimOrphanedLedgerStaging(")]
        self.assertIn('error==ERROR_FILE_NOT_FOUND||error==ERROR_PATH_NOT_FOUND', missing)
        self.assertIn('::lstat(staging.c_str(),&named)==0', missing)
        self.assertIn('if(errno==ENOENT)returntrue;', missing)
        orphan = service[service.index("boolReclaimOrphanedLedgerStaging("):
                         service.index("boolReclaimClaimedLedgerStaging(")]
        ordered = ("ValidOrphanedStagingOwnership(staging,record)",
                   "StagingPathMissing(staging)", "record.remove()", "FlushRemovalDirectory(")
        positions = [orphan.index(value) for value in ordered]
        self.assertEqual(positions, sorted(positions))
        self.assertNotIn('payload.remove()', orphan)
        fixture = compact_cpp((ROOT / "test/persistence/world_save_service_test.cpp")
                              .read_text(encoding="utf-8"))
        for regression in ("LedgerStagingReclaimsValidOrphanAfterPublication",
                           "LedgerStagingPreservesInvalidOrphanOwnership",
                           "LedgerStagingRepeatedPublicationInterruptionsDoNotAccumulateSidecars",
                           "LedgerStagingReclaimsValidOrphanAfterPayloadRemoval",
                           "LedgerStagingPreservesOrphanCopiedFromAnotherWorldOrInstance"):
            self.assertIn('TEST(WorldSaveService,' + regression + ')', fixture)

    def test_staging_directory_identity_excludes_mutable_stamps_on_both_platforms(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        identity = service[service.index("boolidentity(StagingIdentity&result,"):
                           service.index("boolwrite(conststd::string&bytes)")]
        windows, posix = identity.split("#else", 1)
        for implementation, stable, stamp in (
                (windows, "result={info.dwVolumeSerialNumber,info.nFileIndexHigh,info.nFileIndexLow,0,0,0};",
                 "info.ftCreationTime"),
                (posix, "result={static_cast<std::uint64_t>(info.st_dev),"
                 "static_cast<std::uint64_t>(info.st_ino),0,0,0,0};", "info.st_ctimespec")):
            self.assertIn(stable + "if(directory)returntrue;", implementation)
            self.assertLess(implementation.index("if(directory)returntrue;"),
                            implementation.index(stamp))
            for field in ("result[3]=", "result[4]=", "result[5]="):
                self.assertIn(field, implementation)
        self.assertIn("info.st_ctim;", posix)
        encoder = service[service.index("std::stringStagingOwnershipBytes("):
                          service.index("boolValidStagingOwnership(")]
        # No format change: 3 directory, 6 payload and 3 sidecar identity words.
        self.assertIn('std::stringbytes="AROWN001";', encoder)
        self.assertIn('index<3;++index)AppendU64(bytes,world_identity[index]);', encoder)
        self.assertIn('for(constautovalue:staging_identity)AppendU64(bytes,value);', encoder)
        self.assertIn('index<3;++index)AppendU64(bytes,instance_identity[index]);', encoder)
        self.assertIn('native_name.size()>256', encoder)
        orphan = service[service.index("boolValidOrphanedStagingOwnership("):
                         service.index("boolStagingPathMissing(")]
        self.assertIn('kPayloadIdentityOffset=8+3*8;', orphan)
        self.assertLess(orphan.index('recorded.size()<kPayloadIdentityOffset+staging_identity.size()*8'),
                        orphan.index('ReadU64('))

    def test_windows_staging_absence_opens_leaf_without_following_reparse_points(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        missing = service[service.index("boolStagingPathMissing("):
                          service.index("boolReclaimOrphanedLedgerStaging(")]
        windows, posix = missing.split("#ifdefined(_WIN32)", 1)[1].split("#else", 1)
        self.assertIn('constHANDLEleaf=::CreateFileW(Filesystem::NativeFilePath(staging).c_str(),FILE_READ_ATTRIBUTES,'
                      'FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,'
                      'FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_BACKUP_SEMANTICS,nullptr);', windows)
        ordered = ('if(leaf!=INVALID_HANDLE_VALUE){', 'if(!::CloseHandle(leaf))',
                   'cannotclosestagingleafinspectionhandleduringorphancleanup',
                   'preservingstagingownership:payloadleafisstillpresent',
                   'constDWORDerror=::GetLastError();',
                   'if(error==ERROR_FILE_NOT_FOUND||error==ERROR_PATH_NOT_FOUND)returntrue;')
        positions = [windows.index(value) for value in ordered]
        self.assertEqual(positions, sorted(positions))
        self.assertIn('if(!::CloseHandle(leaf))returnrefuse('
                      '"cannotclosestagingleafinspectionhandleduringorphancleanup");', windows)
        self.assertEqual(windows.count('returntrue;'), 1)
        self.assertIn('AddError(nullptr,std::string(reason)+', missing)
        self.assertIn('#endifreturnrefuse("cannotinspectstagingpayloadleafduringorphancleanup");', posix)
        self.assertIn('if(::lstat(staging.c_str(),&named)==0)returnrefuse(', posix)
        self.assertIn('if(errno==ENOENT)returntrue;', posix)
        for following in ('GetFileAttributesW(', 'GetFileAttributesExW(', 'filesystem::exists(', '::stat('):
            self.assertNotIn(following, missing)
        fixture = compact_cpp((ROOT / "test/persistence/world_save_service_test.cpp")
                              .read_text(encoding="utf-8"))
        self.assertIn('TEST(WorldSaveService,LedgerStagingReclaimsOrphansAfterDirectoryChangesAndReportsOccupiedLeaves)',
                      fixture)

    def test_ledger_staging_is_durable_before_hook_and_replacement(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        writer = service[service.index("boolWorldSaveService::save_active_regions("):]
        writer = writer[:writer.index("std::uint64_tWorldSaveService::region_simulation_digest(")]
        ordered = ("validate_save(save_dir,errors)", "ReclaimAbandonedStaging(staging)",
                   "LedgerStagingtemporary(staging)", "temporary.available(errors)", "temporary.prepare(bytes,errors)",
                   "BeforeActiveRegionsReplaceForTesting()", "temporary.valid(errors)",
                   "temporary.record_payload(*artifacts)",
                   "ReplaceMember(temporary.path(),path,errors,artifacts,&temporary.payload())",
                   "if(temporary.installed_at(path))temporary.published(errors)", "ledger=std::move(saved)")
        positions = [writer.index(value) for value in ordered]
        self.assertEqual(positions, sorted(positions))
        self.assertIn("if(artifacts&&temporary.installed_at(path,2))temporary.published(errors)", writer)
        transaction = service[service.index("classLedgerStaging{"):service.index("std::size_tReclaimAbandonedStaging(")]
        ordered = ("m_claim.write(claim)", "FlushAncestorEntries(m_path,errors)",
                   "FlushRemovalDirectory(m_path,errors)", "m_payload.promote_seed(m_path,m_occupied,errors)",
                   "m_payload.write(bytes)", "m_record.write(ownership)", "m_ready=true")
        positions = [transaction.index(value) for value in ordered]
        self.assertEqual(positions, sorted(positions))
        fixture = compact_cpp((ROOT / "test/persistence/world_save_service_test.cpp").read_text(encoding="utf-8"))
        for regression in ("LedgerStagingPreservesUnknownOccupantsAndEmptySave",
                           "LedgerStagingReclaimsOnlyValidOwnedPairsIncludingEmptySave",
                           "LedgerStagingOwnershipSurvivesDirectoryAliases",
                           "LedgerStagingPreservesMalformedAndMismatchedOwnership",
                           "LedgerStagingPreservesMissingOrSubstitutedProofAndPayload",
                           "LedgerStagingPreservesPairCopiedFromAnotherWorldOrFilename",
                           "LedgerStagingPreservesSymlinkAndSpecialFileSubstitutions",
                           "LedgerStagingSubstitutionBeforePublishUsesFreshName",
                           "LedgerStagingPreservesUnreadableOwnership",
                           "CreationLedgerStagingCleansFailuresAndJournalsPublication",
                           "LedgerStagingInterruptedWriteRemovesItsPairAndPreservesLiveLedger",
                           "LedgerOwnershipFlushFailurePreservesLiveLedgerAndRemovesOwnPair"):
            self.assertIn("TEST(WorldSaveService," + regression + ")", fixture)
        restart = compact_cpp((ROOT / "test/common/GameSessionHeadlessWorld_test.cpp").read_text(encoding="utf-8"))
        self.assertIn('ASSERT_TRUE(fs::is_regular_file(ownership));', restart)
        self.assertIn('EXPECT_FALSE(fs::exists(ownership));', restart)

    def test_ledger_payload_retains_only_identity_access_through_windows_publication(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        finish = service[service.index("boolfinish_write("):service.index("boolread_record(")]
        ordered = ("identity(before)", "::CloseHandle(m_handle)",
                   "m_handle=INVALID_HANDLE_VALUE", "::CreateFileW(Filesystem::NativeFilePath(m_path).c_str(),",
                   "access==RetainedAccess::Read?GENERIC_READ:FILE_READ_ATTRIBUTES",
                   "FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE", "identity(after)")
        positions = [finish.index(value) for value in ordered]
        self.assertEqual(positions, sorted(positions))
        self.assertIn("O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC", finish)
        self.assertIn("after==before", finish)
        self.assertIn("before[5]==after[5]", finish)
        self.assertIn("std::equal(before.begin(),before.begin()+4,after.begin())", finish)
        retention = service[service.index("voidretain_publication_identity()"):
                            service.index("voidrecord_artifact(CreatedWorldArtifacts&artifacts)")]
        self.assertLess(retention.index("CreatedWorldArtifacts::retain_file_identity(m_handle)"),
                        retention.index("constboolretired=close()"))
        self.assertIn("m_handle=retained;if(!retired)throwstd::runtime_error(", retention)
        record = service[service.index("voidrecord_artifact(CreatedWorldArtifacts&artifacts)"):
                         service.index("boolremove(unsignedlinks=1,constBoundPublicationStage*stage=nullptr)")]
        self.assertLess(record.index("retain_publication_identity()"),
                        record.index("artifacts.record_staged_file(m_path,m_handle)"))
        self.assertIn("artifacts.record_staged_file(m_path,m_descriptor)", record)
        publication = service.split("boolReplaceRegionFileAtomically(", 2)[1]
        self.assertIn("constDWORDflags=MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH;", publication)
        ordered = ("if(artifacts){artifacts->publish_file(temp,destination);returntrue;}",
                   "::MoveFileExW(Filesystem::NativeFilePath(temp).c_str(),Filesystem::NativeFilePath(destination).c_str(),Detail::SavedMoveFlags(flags))", "constDWORDattributes_error=::GetLastError()",
                   "if(retained_payload)retained_payload->retain_publication_identity();",
                   "autofile=::CreateFileW(Filesystem::NativeFilePath(temp).c_str(),",
                   "Detail::WindowsPublishWithoutReplacement(")
        positions = []
        offset = 0
        for value in ordered:
            position = publication.index(value, offset)
            positions.append(position)
            offset = position + len(value)
        replacement = publication.index("::MoveFileExW(Filesystem::NativeFilePath(temp).c_str(),Filesystem::NativeFilePath(destination).c_str(),Detail::SavedMoveFlags(flags))")
        self.assertIn("if(retained_payload)retained_payload->retain_publication_identity();",
                      publication[:replacement])
        self.assertEqual(positions, sorted(positions))
        self.assertNotIn("retain_file_identity", finish)
        prepare = service[service.index("boolprepare(conststd::string&bytes,"):
                          service.index("boolvalid(std::vector<std::string>*errors)")]
        ordered = ("m_payload.write(bytes)",
                   "m_payload.finish_write(StagingFile::RetainedAccess::Identity,errors)",
                   "m_payload.identity(staging_identity)", "constautoownership=StagingOwnershipBytes(",
                   "m_record.write(ownership)",
                   "m_record.finish_write(StagingFile::RetainedAccess::Read,errors)",
                   "m_ready=true")
        positions = [prepare.index(value) for value in ordered]
        self.assertEqual(positions, sorted(positions))
        fixture = compact_cpp((ROOT / "test/persistence/world_save_service_test.cpp")
                              .read_text(encoding="utf-8"))
        self.assertIn("TEST(WorldSaveService,LedgerStagingPublishesCreatesAndReplacementsWithoutDebris)", fixture)

    def test_ledger_claim_is_durable_before_payload_promotion_and_completion(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        transaction = service[service.index("classLedgerStaging{"):
                              service.index("boolStagingNameHasPrefix(")]
        constructor = transaction[:transaction.index("~LedgerStaging()")]
        self.assertIn("m_payload(OwnershipPath(m_path),StagingFile::Mode::Create)", constructor)
        self.assertIn("m_claim(ClaimPath(m_path),StagingFile::Mode::Create)", constructor)
        self.assertNotIn("m_payload(m_path,StagingFile::Mode::Create)", constructor)
        prepare = transaction[transaction.index("boolprepare("):transaction.index("boolvalid(")]
        ordered = ("m_payload.write(seed)", "m_claim.write(claim)",
                   "m_claim.finish_write(StagingFile::RetainedAccess::Read,errors)",
                   "FlushAncestorEntries(m_path,errors)", "FlushRemovalDirectory(m_path,errors)",
                   "m_payload.promote_seed(m_path,m_occupied,errors)",
                   "!FlushRemovalDirectory(m_path,errors))returnfalse;",
                   "m_payload.truncate_payload()", "m_payload.write(bytes)",
                   "m_payload.finish_write(StagingFile::RetainedAccess::Identity,errors)",
                   "m_payload.identity(staging_identity)", "m_record.open(StagingFile::Mode::Create)",
                   "m_record.write(ownership)",
                   "m_record.finish_write(StagingFile::RetainedAccess::Read,errors)",
                   "m_ready=true", "m_claim.remove()", "m_claim.close()")
        positions = []
        offset = 0
        for fragment in ordered:
            offset = prepare.index(fragment, offset)
            positions.append(offset)
        self.assertEqual(positions, sorted(positions))
        promotion = service[service.index("boolpromote_seed("):
                            service.index("booltruncate_payload(")]
        windows, posix = promotion.split("#ifdefined(_WIN32)", 1)[1].split("#else", 1)
        self.assertIn("::MoveFileExW(Filesystem::NativeFilePath(m_path).c_str(),Filesystem::NativeFilePath(destination).c_str(),Detail::SavedMoveFlags(MOVEFILE_WRITE_THROUGH))", windows)
        self.assertNotIn("MOVEFILE_REPLACE_EXISTING", windows)
        self.assertIn("occupied=error==ERROR_FILE_EXISTS||error==ERROR_ALREADY_EXISTS;", windows)
        self.assertEqual(posix.count("occupied=errno==EEXIST;"), 3)
        writer = service[service.index("boolWorldSaveService::save_active_regions("):]
        self.assertIn("if(!temporary.prepare(bytes,errors)){if(temporary.occupied())continue;", writer)
        self.assertIn("SYS_renameat2", posix)
        self.assertIn("RENAME_NOREPLACE", posix)
        self.assertIn("::renamex_np(m_path.c_str(),destination.c_str(),RENAME_EXCL)", posix)
        self.assertLess(posix.index("::link(m_path.c_str(),destination.c_str())"),
                        posix.index("!matches_name(2)||::unlink(m_path.c_str())"))
        staging = service[service.index("classStagingFile{"):
                          service.index("classLedgerStaging{")]
        writer = staging[staging.index("boolwrite(conststd::string&bytes)"):
                         staging.index("boolappend(")]
        self.assertIn("returnappend(bytes)&&flush();", writer)
        flushing = staging[staging.index("boolflush()const{"):
                           staging.index("boolreplace(")]
        for flush in ("Detail::FlushSavedFile(m_handle)", "SyncSavedFile(m_descriptor)"):
            self.assertIn(flush, flushing)
        windows, posix = flushing.split("#ifdefined(_WIN32)", 1)[1].split("#else", 1)
        self.assertIn("returnDetail::FlushSavedFile(m_handle);", windows)
        # The counting helper must still issue the real flush.
        artifacts = compact_cpp((ROOT / "src/luminumbra_common/persistence/CreatedWorldArtifacts.h")
                                .read_text(encoding="utf-8"))
        helper = artifacts[artifacts.index("inlineboolFlushSavedFile(HANDLEfile){"):]
        helper = helper[:helper.index("}") + 1]
        self.assertIn("return::FlushFileBuffers(file)!=0;", helper)
        # Barriers are skipped only through the scoped non-durable test seam.
        self.assertIn("if(detail::SkipDurabilityBarrierForTesting())returntrue;", helper)
        service_source = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                                     .read_text(encoding="utf-8"))
        sync = service_source[service_source.index("intSyncSavedFile(intdescriptor){"):]
        sync = sync[:sync.index("}") + 1]
        self.assertIn("if(detail::SkipDurabilityBarrierForTesting())return0;return::fsync(descriptor);", sync)
        self.assertIn("while(flushed!=0&&errno==EINTR);returnflushed==0;", posix)
        self.assertIn("if(!payload_remains&&m_claim_created&&!m_claim.remove())", transaction)

    def test_incomplete_ledger_reclaim_requires_reserved_identity_and_nofollow_inspection(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        reclaim = service[service.index("boolReclaimClaimedLedgerStaging("):
                          service.index("std::filesystem::pathNextLedgerTempPath(")]
        ordered = ("ValidOrphanedStagingOwnership(staging,claim,&reserved)",
                   "reserved!=StablePayloadIdentity(reserved)",
                   "payload.identity(present,false,2)", "StablePayloadIdentity(present)!=reserved",
                   "!payload.matches_name(2)", "seed.identity(seed_identity,false,2)",
                   "StablePayloadIdentity(seed_identity)==reserved", "seed.remove(2)",
                   "seed.close()", "payload.remove()", "payload.close()",
                   "StagingPathMissing(staging)", "claim.remove()")
        positions = [reclaim.index(value) for value in ordered]
        self.assertEqual(positions, sorted(positions))
        self.assertIn("ReclaimOrphanedLedgerStaging(staging)", reclaim)
        cleanup = service[service.index("std::size_tReclaimAbandonedStaging("):]
        self.assertIn('if(StagingNameEquals(entry_path.extension(),".claim"))', cleanup)
        self.assertIn("staging.replace_extension();if(ReclaimClaimedLedgerStaging(staging))", cleanup)
        native = service[service.index("classStagingFile{"):
                         service.index("std::filesystem::pathOwnershipPath(")]
        self.assertIn("O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC", native)
        self.assertIn("FILE_FLAG_OPEN_REPARSE_POINT", native)
        self.assertIn("ReadFileIdentity(path,named)", native)
        self.assertIn("CreatedWorldArtifacts::remove_bound_entry(m_path,m_descriptor,false,stage)", native)
        self.assertIn("info.nNumberOfLinks>links", native)
        self.assertIn("info.st_nlink>links", native)

    def test_claim_interruption_regressions_cover_recovery_and_refusals(self):
        fixture = compact_cpp((ROOT / "test/persistence/world_save_service_test.cpp")
                              .read_text(encoding="utf-8"))
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        # These tests exercise new recovery, rather than only preserving files
        # which the earlier implementation already left untouched.
        self.assertIn("boolReclaimClaimedLedgerStaging(", service)
        for regression in ("LedgerStagingRepeatedClaimInterruptionsDoNotAccumulatePayloads",
                           "LedgerStagingIncompleteClaimsRequireCanonicalProofAndReservedIdentity",
                           "LedgerStagingIncompleteClaimSurvivesTornCompletionAndPayloadWrites",
                           "LedgerStagingIncompleteClaimsRecoverOnlyTheirReservationLinks",
                           "LedgerStagingIncompleteClaimsPreserveNonregularLeavesUntilRestored",
                           "LedgerStagingIncompleteClaimsPreserveUnreadableProofUntilRetry"):
            self.assertIn("TEST(WorldSaveService," + regression + ")", fixture)
        self.assertIn("for(constintpoint:{0,1,2})", fixture)
        self.assertIn("attempt<8", fixture)
        self.assertIn("changed.resize(79)", fixture)
        self.assertIn("changed.assign(513,'x')", fixture)
        self.assertIn("BindOwnershipInstance(interrupted.claim_bytes,interrupted.claim)", fixture)

    def test_staging_refusals_preserve_specific_diagnostics_without_an_errors_vector(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        add_error = service[service.index("voidAddError("):service.index("boolReadAmbientAnchor(")]
        self.assertIn('else{LUMINUMBRA_CORE_ERROR("{}",message);}', add_error)
        for reason in ("cannot identify staging file before closing writer",
                       "cannot close staging writer",
                       "cannot retain unchanged staging identity after closing writer",
                       "cannot write and flush staging payload",
                       "cannot identify staging save directory",
                       "cannot identify completed staging payload",
                       "cannot identify staging ownership instance",
                       "cannot encode staging ownership filename or instance",
                       "cannot write and flush staging ownership",
                       "cannot exclusively create and identify staging payload",
                       "cannot exclusively create and identify staging ownership",
                       "staging ownership has not been prepared",
                       "cannot read complete unchanged staging ownership within 512-byte limit",
                       "staging payload name no longer matches retained identity",
                       "staging ownership name no longer matches retained identity",
                       "staging ownership bytes do not match directory, payload, instance or filename"):
            self.assertIn('refuse("' + re.sub(r"\s+", "", reason) + '"', service)

    def test_windows_case_aliases_cannot_bypass_ledger_ownership_cleanup(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        matching = service[service.index("boolStagingNameHasPrefix("):
                           service.index("std::size_tReclaimAbandonedStaging(")]
        self.assertIn("if(native_name.size()<native_prefix.size())returnfalse;", matching)
        self.assertIn("#ifdefined(_WIN32)", matching)
        self.assertIn("unit>='A'&&unit<='Z'?unit+('a'-'A'):unit", matching)
        self.assertIn("returnfold(left)==fold(right);#elsereturnleft==right;", matching)
        self.assertIn("name.native().size()==expected.native().size()&&StagingNameHasPrefix(name,expected)", matching)
        cleanup = service[service.index("std::size_tReclaimAbandonedStaging("):]
        for call in ('StagingNameHasPrefix(entry_path.filename(),prefix)',
                     'StagingNameEquals(destination.filename(),"active-regions.arl")',
                     'StagingNameEquals(entry_path.extension(),".owner")'):
            self.assertLess(cleanup.index(call),
                            cleanup.index("StagingFileabandoned(entry_path,StagingFile::Mode::Inspect)"))

    def test_metadata_cleanup_fixture_exercises_validated_clock_bytes(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        start = service.index("boolWorldSaveService::save_metadata(")
        metadata = service[start:service.index("boolWorldSaveService::save_metadata_and_active_regions(", start)]
        reclaim = metadata.index("ReclaimAbandonedStaging(destination);")
        for validation in ("validate_save(save_dir,errors)",
                           "Persistence::WorldClockAuthority::ReadMetadata(metadata,clock,clock_error)",
                           "ReadAmbientAnchor(metadata,ambient_anchor,clock_error)",
                           "read_clock_metadata(save_dir,previous_clock,requires_active_regions,errors)",
                           "if(requires_active_regions&&!has_clock)"):
            self.assertLess(metadata.index(validation), reclaim)
        self.assertLess(reclaim, metadata.index("WriteDurableRegionTemp("))
        fixture = compact_cpp((ROOT / "test/persistence/world_save_service_test.cpp")
                              .read_text(encoding="utf-8"))
        start = fixture.index("TEST(WorldSaveService,EmptyLedgerAndMetadataSavesReclaimBeforeTheirWriteOrNoop)")
        cleanup = fixture[start:fixture.index("TEST(WorldSaveService,LoadFromEmpty", start)]
        self.assertIn("clock.write_metadata(metadata);", cleanup)
        first_save = "ASSERT_TRUE(WorldSaveService::save_metadata(metadata.dump(),save_dir.path()));"
        baseline = 'constautovalid=ReadFileBytes(save_dir.path()/"world_info.json");'
        self.assertLess(cleanup.index(first_save), cleanup.index(baseline))
        self.assertIn("ASSERT_EQ(nlohmann::json::parse(valid),metadata);", cleanup)
        self.assertLess(cleanup.index(baseline), cleanup.index("for(constauto*invalid:"))
        self.assertEqual(cleanup.count("ASSERT_TRUE(WorldSaveService::save_metadata(valid,save_dir.path()));"), 1)
        self.assertNotIn('ASSERT_TRUE(WorldSaveService::save_metadata("{}",', cleanup)
        self.assertIn('EXPECT_FALSE(WorldSaveService::save_metadata("{}",save_dir.path()));', cleanup)
        self.assertIn('EXPECT_EQ(ReadFileBytes(metadata_staging),"partialmetadata");', cleanup)

    def test_recursive_watcher_regression_uses_native_paths_and_observed_parent_time(self):
        watcher = compact_cpp((ROOT / "src/luminumbra_client/ui/core/UIHotReload.cpp")
                              .read_text(encoding="utf-8"))
        self.assertIn("extensions.insert(extension);", watcher)
        self.assertIn("std::filesystem::recursive_directory_iterator(directoryPath)", watcher)
        self.assertIn("if(m_watchedFiles.contains(path))continue;", watcher)
        self.assertIn("(*callback)(Filesystem::GenericUtf8PathString(filePath));", watcher)
        for method, next_method in (("TriggerReload", "ReloadAll"),
                                    ("ReloadAll", "CheckFileChanged")):
            delivery = watcher[watcher.index("UIHotReload::" + method):
                               watcher.index("UIHotReload::" + next_method)]
            self.assertIn("constautocallback=m_reloadCallback;", delivery)
            self.assertLess(delivery.index("constautocallback=m_reloadCallback;"),
                            delivery.index("(*callback)("))
        fixture = compact_cpp((ROOT / "test/persistence/world_open_refusal_test.cpp")
                              .read_text(encoding="utf-8"))
        start = fixture.index("TEST_F(WorldOpenRefusal,DirectoryWatchesRetainBothFiltersAndDiscoverNestedFiles)")
        discovery = fixture[start:fixture.index("TEST_F(WorldOpenRefusal,DirectoryWatchWildcard", start)]
        self.assertIn("ASSERT_EQ(fs::last_write_time(ui),parent_time);", discovery)
        self.assertNotIn("fs::last_write_time(ui,", discovery)
        self.assertIn('reload.WatchDirectory(ui,"rml");', discovery)
        self.assertIn('reload.WatchDirectory(ui,".rcss");', discovery)
        self.assertIn("Filesystem::GenericUtf8PathString(documents[0])", discovery)
        self.assertIn("Filesystem::GenericUtf8PathString(documents[1])", discovery)
        wildcard = fixture[fixture.index("TEST_F(WorldOpenRefusal,DirectoryWatchWildcard", start):]
        self.assertIn('Filesystem::GenericUtf8PathString(ui/"new.txt")', wildcard)

    def test_cancelled_validation_fixture_owns_a_mutable_stop_source(self):
        fixture = compact_cpp((ROOT / "test/persistence/world_open_refusal_test.cpp")
                              .read_text(encoding="utf-8"))
        start = fixture.index("TEST_F(WorldOpenRefusal,CancelledValidationNeverReportsAValidSaveOrLeavesPartialAuthority)")
        cancellation = fixture[start:fixture.index("TEST_F(WorldOpenRefusal,InvalidMetadata", start)]
        self.assertIn("std::stop_sourcecancellation;", cancellation)
        self.assertNotIn("conststd::stop_sourcecancellation;", cancellation)
        self.assertIn("ASSERT_TRUE(cancellation.request_stop());", cancellation)
        self.assertIn("ASSERT_TRUE(cancellation.stop_requested());", cancellation)

    def test_plant_staging_is_reclaimed_outside_the_strict_region_scan(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        start = service.index("boolWorldSaveService::save_plant_entities(")
        end = service.index("boolWorldSaveService::load_plant_entities(", start)
        save = service[start:end]
        self.assertIn("constautostaging=save_dir/path.filename();", save)
        self.assertLess(save.index("ReclaimAbandonedStaging(staging,true);"),
                        save.index("FileBytesEqual(path,m_bytes)"))
        self.assertIn("WriteFileDurably(path,", save)
        self.assertIn(",staging,errors)", save)

    def test_region_and_manifest_staging_share_the_unscanned_save_root(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        self.assertIn("constautodirectory=destination.parent_path();", service)
        self.assertNotIn(".lexically_normal()", service)
        start = service.index("std::size_tReclaimAbandonedStaging(")
        end = service.index("returnreclaimed;", start)
        self.assertIn('destination.has_parent_path()?destination.parent_path():'
                      'std::filesystem::path(".")', service[start:end])
        self.assertIn("returndirectory.parent_path().parent_path()/destination.filename();", service)
        self.assertNotIn('/".."/".."', service)
        for function, destination in (("WriteRegionFile", "path"),
                                      ("WriteWorldManifest", "manifest_path")):
            start = service.index("bool" + function + "(")
            end = service.index("returntrue;", start)
            write = service[start:end]
            self.assertIn("constautostaging=WorldSaveService::region_staging_path(" +
                          destination + ");", write)
            self.assertIn("ReclaimAbandonedStaging(staging);", write)
            self.assertIn("WriteDurableRegionTemp(staging,", write)

    def test_far_snapshot_owner_paths_never_reload_durable_regions(self):
        world = compact_cpp((ROOT / "src/luminumbra_common/systems/SHIELD_WorldSystem.cpp")
                            .read_text(encoding="utf-8"))
        for name in ("capture_far_lod_sdf_snapshot", "is_far_lod_sdf_snapshot_current"):
            owner = cpp_block(world, "SHIELD_WorldSystem::" + name + "(")
            for disk_lookup in ("read_committed_chunk(", "find_authoritative_chunk(",
                                "m_durable_chunk_loader(", "m_durable_chunks"):
                self.assertNotIn(disk_lookup, owner)
        worker = compact_cpp((ROOT / "src/luminumbra_client/rendering/FarLodSystem.cpp")
                             .read_text(encoding="utf-8"))
        build = cpp_block(worker, "FarLodWorkerBuildOutcomeBuildFarLodWorkerTile(")
        self.assertIn("read_authoritative_region_chunks(", build)
        self.assertIn("neighbor_z=rz-1;neighbor_z<=rz+1;", build)
        self.assertIn("neighbor_x=rx-1;neighbor_x<=rx+1;", build)

    def test_durable_chunk_loader_is_fenced_on_the_existing_worker_pool(self):
        world = compact_cpp((ROOT / "src/luminumbra_common/systems/SHIELD_WorldSystem.cpp")
                            .read_text(encoding="utf-8"))
        read = cpp_block(world, "SHIELD_WorldSystem::read_committed_chunk(")
        self.assertEqual(read.count("RunWorkerBoundary("), 1)
        worker = cpp_block(read, "RunWorkerBoundary(m_job_system,\"committed-chunk-read\",[&]")
        self.assertIn("chunk=m_durable_chunk_loader(coords);", worker)
        self.assertLess(worker.index("chunk->get_coords()!=coords"),
                        worker.index("if(prepare_water)"))
        self.assertIn("ComputeHighWaterSeedColumn(*inputs,coords,WaterSeedSite::DurableLoad);", worker)
        self.assertLess(read.index("RunWorkerBoundary("),
                        read.index("record_durable_read_failure(error.what());returnnullptr;"))
        fault = cpp_block(world, "SHIELD_WorldSystem::record_durable_read_failure(")
        self.assertLess(fault.index("m_durable_read_failed=true;"),
                        fault.index("m_durable_chunk_fault(message)"))
        # A worker loads the column itself: its pool may be waiting for this read.
        inspect = cpp_block(world, "SHIELD_WorldSystem::inspect_water_column(")
        self.assertIn("if(!JobSystem::is_worker_thread()){"
                      "committed=read_committed_chunk(coords);}elseif(m_durable_chunks.contains(id))",
                      inspect)
        own_read = cpp_block(inspect, "elseif(m_durable_chunks.contains(id))")
        self.assertIn("committed=m_durable_chunk_loader(coords);", own_read)
        self.assertNotIn("RunWorkerBoundary(", own_read)
        self.assertIn("record_durable_read_failure(error.what());returnnullptr;", own_read)
        helper = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorkerBoundary.h")
                             .read_text(encoding="utf-8"))
        self.assertIn("jobs->io_executor().dispatch(&Task::Execute,task,operation)", helper)
        self.assertIn("completed.get();", helper)
        self.assertIn("if(!jobs||Persistence::detail::CurrentThreadOwnsSaveTransaction())", helper)
        inline = cpp_block(helper, "if(jobs->is_current_worker()||jobs->io_executor().is_current_worker())")
        self.assertIn("work();return;", inline)
        self.assertLess(helper.index("if(jobs->is_current_worker()||jobs->io_executor().is_current_worker())"),
                        helper.index("std::make_shared<Task>"))
        refusal = cpp_block(helper, "if(!jobs->io_executor().dispatch(")
        # The compacted form has no whitespace, including after throw.
        self.assertIn("throwWorkerBoundaryUnavailable();", refusal)
        self.assertNotIn("work();", refusal)
        update = cpp_block(world, "SHIELD_WorldSystem::update(entt::registry&registry,"
                           "conststd::vector<Vec3>&anchor_positions,")
        # An update without anchors keeps the first-update restoration pending.
        self.assertIn("initial_durable_activation=m_first_update&&m_durable_residency&&"
                      "!m_durable_chunks.empty()&&!anchor_positions.empty();"
                      "if(!anchor_positions.empty()){m_first_update=false;}", update)
        self.assertIn("m_update_tick_counter++;constboolinterval_activation="
                      "m_update_tick_counter>=STREAMING_ACTIVATION_INTERVAL_FRAMES;", update)
        activation = cpp_block(update, "if(initial_durable_activation||interval_activation)")
        self.assertIn("activation_ran_this_tick=update_chunk_activation("
                      "anchor_positions,physics_system,!interval_activation);", activation)
        self.assertEqual(cpp_block(update, "if(interval_activation)"),
                         "{m_update_tick_counter=0;}")

    def test_session_digests_and_active_source_reads_use_worker_boundaries(self):
        session = compact_cpp((ROOT / "src/luminumbra_common/world/GameSession.cpp")
                              .read_text(encoding="utf-8"))
        schedule = cpp_block(session, "GameSession::RunRegionScheduler(")
        digest = cpp_block(schedule, "RunWorkerBoundary(m_jobSystem,")
        self.assertIn("digest_operation.emplace(directory,m_regionRequiresIndex)", digest)
        self.assertIn("digest_operation->digest(key,inputs)", digest)
        state_hash = cpp_block(session, "GameSession::CaptureAuthorityHashes(")
        self.assertIn("RunWorkerBoundary(m_jobSystem,\"authority-digest-open\",[&]{"
                      "operation.emplace(directory,m_regionRequiresIndex);});", state_hash)
        self.assertIn("prepared=operation->prepare(key,inputs)",
                      cpp_block(state_hash, "RunWorkerBoundary(m_jobSystem,\"authority-digest-prepare\",[&]{if(operation)"))
        attach = cpp_block(session, "GameSession::EnableFarWorldAuthorityProducer(")
        self.assertIn("candidate->admit_saved_source(",
                      cpp_block(attach, "RunWorkerBoundary(m_jobSystem,"))
        pump = cpp_block(session, "GameSession::PumpFarWorldAuthorityCapture(")
        self.assertIn("refresh_saved_source(",
                      cpp_block(pump, "RunWorkerBoundary(m_jobSystem,"))
        active = cpp_block(pump, "if(m_farWorldAuthorityProducer->capture_status().active)")
        self.assertIn("RunWorkerBoundary(m_jobSystem,\"far-source-capture\",[&]{"
                      "pump_started=true;m_farWorldAuthorityProducer->pump_capture();});", active)
        refused = cpp_block(active, "if(!pump_started)")
        self.assertIn("FenceFarWorldAuthorityReads(true);", refused)
        self.assertIn("m_farWorldAuthorityProducer->pump_capture();", refused)
        self.assertIn("producer.fence_source_reads(false);", refused)

    def test_client_saves_fence_streaming_before_worker_io_and_preserve_joined_transactions(self):
        session = compact_cpp((ROOT / "src/luminumbra_common/world/GameSession.cpp")
                              .read_text(encoding="utf-8"))
        save = cpp_block(session, "GameSession::SaveWorldStateToImpl(")
        self.assertIn("constautosave=", save)
        self.assertLess(save.index("quiesce_streaming_jobs_for_save();"),
                        save.index("constautosave="))
        work = cpp_block(save, "constautosave=")
        self.assertLess(work.index("CaptureSave(snapshot,completion,false)"),
                        work.index("snapshot.Write(report,this,&completion)"))
        writer = cpp_block(session, "GameSession::SaveSnapshot::Write(")
        self.assertIn("ClockConfigurationCompatible(save_dir,m_activeRegionsEnabled)", writer)
        self.assertIn("return save();".replace(" ", ""),
                      cpp_block(save, "if(Persistence::SaveTransaction::active_for(save_dir))"))
        self.assertIn("RunWorkerBoundary(m_jobSystem,\"world-save\",[&]{saved=save();});", save)

    def test_session_save_owns_validation_payloads_metadata_and_acknowledgement(self):
        session = compact_cpp((ROOT / "src/luminumbra_common/world/GameSession.cpp")
                              .read_text(encoding="utf-8"))
        capture = cpp_block(session, "GameSession::CaptureSave(")
        guard = "constPersistence::WorldSaveService::SaveOwnershipownership;"
        sync = cpp_block(session, "GameSession::SaveWorldStateToImpl(")
        start = cpp_block(session, "GameSession::StartAutosave(")
        for caller in (sync, start):
            self.assertLess(caller.rindex("quiesce_streaming_jobs_for_save();"), caller.index(guard))
            self.assertLess(caller.index(guard), caller.index("CaptureSave("))
        for operation in ("BuildPlantEntitySnapshot(m_registry,plant_snapshot,plant_error)",
                          "state.dirty_chunk_ids()", "chunk->capture_save_snapshot()",
                          "chunk_save_acknowledgement(chunks)", "m_activeRegionLedger.mark_saved("):
            self.assertIn(operation, capture)

        writer = cpp_block(session, "GameSession::SaveSnapshot::Write(")
        ownership = writer.index("constPersistence::WorldSaveService::SaveOwnershipsave_ownership;")
        self.assertEqual(writer[:ownership].count("{") - writer[:ownership].count("}"), 1)
        for operation in ("WorldReadScopechunk_reads;", "SaveFactsScopesave_facts(save_dir)",
                          "ClockConfigurationCompatible(save_dir,m_activeRegionsEnabled)",
                          "validate_save(save_dir)", "SavedPresetCompatible(save_dir,m_savedPresetJson)",
                          "prepared_chunks.prepare(", "PrepareSessionEnergy(",
                          "prepared_chunks.publish(", "prepared_plants.publish(",
                          "write_file_durably(energy_path,prepared_energy.bytes)",
                          "SaveWorldMetadataTo(", "ReconcileWorldStateMetadataTo(",
                          "transaction->defer_until_commit(completion->acknowledge)", "outer->Commit()"):
            self.assertLess(ownership, writer.index(operation))

        self.assertLess(start.index("CaptureSave(*snapshot,pending->completion,true)"),
                        start.index("std::async("))
        worker = cpp_block(start, "std::async(")
        self.assertIn("DetachedWriterScopedetached;", worker)
        self.assertIn("inputs->Write(&result.report)", worker)
        self.assertNotIn("this", worker)
        collect = cpp_block(session, "GameSession::CollectAutosave(")
        self.assertLess(collect.index("pending->writer.get()"),
                        collect.index("pending->completion.acknowledge()"))

    def test_writers_hold_shared_ownership_through_cleanup_and_publication(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        for name in ("save_metadata", "save_metadata_and_active_regions", "save_plant_entities",
                     "save_active_regions", "upsert_container_records", "save_dirty_chunks",
                     "write_file_durably", "remove_file_and_staging",
                     "create_file_durably", "rename_file_durably"):
            start = service.index("WorldSaveService::" + name + "(")
            body = service.index("{", start)
            self.assertTrue(service[body:].startswith("{constSaveGuardguard;"), name)
        plant_publish = service.index("boolWorldSaveService::PreparedPlantWrite::publish(")
        plant_body = service.index("{", plant_publish)
        self.assertTrue(service[plant_body:].startswith("{constSaveGuardguard;"))
        # The prepared records retain ownership from validation through publication.
        data = service[service.index("structWorldSaveService::PreparedWorldWrite::Data{"):
                       service.index("WorldSaveService::PreparedWorldWrite::PreparedWorldWrite()")]
        self.assertIn("SaveOwnershipownership;", data)
        prepare = service[service.index("boolWorldSaveService::PreparedWorldWrite::prepare("):
                          service.index("boolWorldSaveService::PreparedWorldWrite::publish(")]
        self.assertLess(prepare.index("std::make_unique<Data>()"),
                        prepare.index("validate_save(save_dir"))
        self.assertLess(prepare.index("std::make_unique<Data>()"),
                        prepare.index("ReadRegionFile("))
        self.assertIn("m_data=std::move(candidate);", prepare)
        publish = service[service.index("boolWorldSaveService::PreparedWorldWrite::publish("):]
        self.assertLess(publish.index("autoprepared=std::move(m_data);"),
                        publish.index("WriteRegionFile("))
        self.assertLess(publish.index("WriteRegionFile("),
                        publish.index("WriteWorldManifest("))
        self.assertIn("std::recursive_mutex&SaveMutex()", service)
        self.assertIn("m_lock(SaveMutex(),std::defer_lock)", service)
        self.assertIn("m_lock.lock();", service)
        self.assertNotIn("PairedSaveGuard", service)
        # Scope includes the real read/merge, not just temporary-file creation.
        upsert = service[service.index("boolWorldSaveService::upsert_container_records("):]
        self.assertLess(upsert.index("constSaveGuardguard;"),
                        upsert.index("ReadRegionFile("))
        shared = service[service.index("boolWorldSaveService::write_file_durably("):]
        self.assertLess(shared.index("constSaveGuardguard;"),
                        shared.index("ReclaimAbandonedStaging(destination);"))
        self.assertLess(shared.index("ReclaimAbandonedStaging(destination);"),
                        shared.index("WriteFileDurably("))

    def test_energy_empty_and_nonempty_saves_share_owned_cleanup(self):
        session = compact_cpp((ROOT / "src/luminumbra_common/world/GameSession.cpp")
                              .read_text(encoding="utf-8"))
        energy = cpp_block(session, "GameSession::SaveSnapshot::Write(")
        self.assertIn('WorldSaveService::remove_file_and_staging(energy_path)',
                      energy)
        self.assertIn('WorldSaveService::write_file_durably(energy_path,prepared_energy.bytes)',
                      energy)
        self.assertNotIn("fs::remove(", energy)
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        ledger = service[service.index("boolWorldSaveService::save_active_regions("):]
        self.assertLess(ledger.index("ReclaimAbandonedStaging(staging);"),
                        ledger.index("if(!has_ledger)"))
        remove = service[service.index("boolWorldSaveService::remove_file_and_staging("):]
        self.assertLess(remove.index("ReclaimAbandonedStaging(destination);"),
                        remove.index("PublicationFilesystem::remove(destination,error);"))

    def test_roundtrip_export_requests_a_complete_snapshot(self):
        scenario = compact_cpp((ROOT / "src/luminumbra_client/core/scenarios/PersistenceRoundtrip.cpp")
                               .read_text(encoding="utf-8"))
        self.assertIn("SaveWorldStateTo(config.persistence_session_dir,&save_report,true)", scenario)
        self.assertIn("CaptureEditedChunks(restricted,world_system->"
                      "CheckedWaterSimWindowCursor(game_session->GetWaterSystem()))", scenario)
        self.assertIn("CaptureEditedChunks(restricted,saved_water_cursor)", scenario)
        self.assertIn("CaptureAuthorityHashes(restricted,cursor,std::nullopt,{},{},"
                      "Persistence::AuthorityCaptureParts::Chunk)", scenario)
        self.assertEqual(scenario.count("hashes.capture->streamed"), 2)
        self.assertNotIn("save_service.world_hash(", scenario)

    def test_client_complete_saves_include_metadata(self):
        exit_save = compact_cpp((ROOT / "src/luminumbra_client/app/SessionExit.h")
                                .read_text(encoding="utf-8"))
        self.assertIn("if(session->SaveWorld())mark_saved();", exit_save)
        self.assertIn("if(!gameSession->SaveWorld()){", self.client)

    def test_new_fixture_publishes_metadata_after_required_state(self):
        fixture = compact_cpp((ROOT / "src/luminumbra_common/persistence/SyntheticSaveFixture.cpp")
                              .read_text(encoding="utf-8"))
        self.assertLess(fixture.index("WorldSaveService{}.save_world("),
                        fixture.index("WorldSaveService::save_metadata("))

    def test_empty_plant_roster_has_the_same_indexed_publication_as_a_live_roster(self):
        service = compact_cpp((ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp")
                              .read_text(encoding="utf-8"))
        writer = cpp_block(service, "boolWorldSaveService::PreparedPlantWrite::publish(")
        self.assertIn("TransactionScopescope(save_dir,{kPlantPath},errors,true);", writer)
        self.assertNotIn("m_empty", writer)
        self.assertNotIn("remove(", writer)
        self.assertLess(writer.index("TransactionScopescope(save_dir,{kPlantPath},errors,true);"),
                        writer.index("FileBytesEqual(path,m_bytes)"))
        self.assertIn("WriteFileDurably(path,m_bytes,staging,errors)&&scope.commit(errors)", writer)


class CaptureFailureSourceContract(unittest.TestCase):
    def test_showcase_parse_failure_refuses_even_after_paths_were_assigned(self):
        source = compact_cpp((ROOT / "src/luminumbra_client/core/scenarios/SkinnedMeshVisualSmoke.cpp")
                             .read_text(encoding="utf-8"))
        spawn = cpp_block(source, "SkinnedMeshVisualTargetSpawnSkinnedMeshVisualEntity(")
        parse = cpp_block(spawn, "try")
        # Syntax errors and wrong types in any field share the same refusal, including
        # a bad label encountered after both paths have already been assigned.
        for field, destination in (("mesh", "mesh_rel"), ("clip", "clip_rel"),
                                   ("label", "showcase_label")):
            self.assertIn(destination + '=j.value("' + field + '",', parse)
        refused = cpp_block(spawn, "catch(...)")
        self.assertIn("LUMINUMBRA_CORE_ERROR(", refused)
        self.assertIn("refusingcapture", refused)
        self.assertIn('target.failure_reason="showcase_model_config_invalid";', refused)
        self.assertTrue(refused.endswith("returntarget;}"))
        self.assertLess(spawn.index(refused), spawn.index("conststd::filesystem::pathgmesh="))
        self.assertLess(spawn.index(refused), spawn.index("registry.create()"))

    def test_skinned_spawn_failure_propagates_to_nonzero_process_status(self):
        source = compact_cpp((ROOT / "src/luminumbra_client/core/ScenarioRunnerDrive.cpp")
                             .read_text(encoding="utf-8"))
        drive = cpp_block(source, "boolScenarioRunnerImpl::driveSkinnedMeshVisual(")
        attempt = cpp_block(drive, "if(!skinned_mesh_spawn_attempted)")
        refused = cpp_block(attempt, "if(!skinned_mesh_visual_target.spawned)")
        for statement in ("LUMINUMBRA_CORE_ERROR(", "scenario_failed=true;",
                          "scenario_failure_reason=skinned_mesh_visual_target.failure_reason;",
                          "exit_code=2;", "glfwSetWindowShouldClose(window,true);"):
            self.assertIn(statement, refused)
        self.assertTrue(refused.endswith("returntrue;}"))
        self.assertLess(attempt.index("SpawnSkinnedMeshVisualEntity("), attempt.index(refused))
        self.assertLess(drive.index(refused), drive.index("if(scenario_config.wildlife"))
        self.assertLess(drive.index(refused), drive.index("ApplySkinnedMeshVisualCamera("))
        dispatch = cpp_block(source, "ScenarioRunnerImpl::onGameStateInGame(")
        self.assertIn("driveSkinnedMeshVisual(deltaTime)", dispatch)
        self.assertIn("returnscenario_failed?InGameDrive::kBreakCase:InGameDrive::kHandled;", dispatch)
        client = compact_cpp((ROOT / "src/luminumbra_client/main_client.cpp")
                             .read_text(encoding="utf-8"))
        self.assertIn("returnexit_code;", client)

    def test_preview_deadline_report_failure_preserves_terminal_diagnostic_and_status(self):
        for name, diagnostic in (("main.cpp", "static-preview"), ("ViewportServe.cpp", "viewport")):
            with self.subTest(source=name):
                source = (ROOT / "tools/static_preview" / name).read_text(encoding="utf-8")
                report = source.index('WriteJson(')
                catch = source.index("catch (...)", report)
                reason = cpp_block(source[catch:], "catch (...)")
                self.assertIn("report is best-effort", reason)
                self.assertIn("must not prevent the deadline", reason)
                self.assertIn("exit status 124", reason)
                terminal = source[source.index(reason, catch) + len(reason):]
                self.assertRegex(terminal, r'^\s*std::cerr << "' + diagnostic +
                                 r' watchdog deadline exceeded\\n" << std::flush;\s*std::_Exit\(124\);')

    def test_preview_refusal_report_failure_preserves_primary_error_and_status(self):
        for name, diagnostic in (("main.cpp", "static-preview"), ("ViewportServe.cpp", "viewport")):
            with self.subTest(source=name):
                source = (ROOT / "tools/static_preview" / name).read_text(encoding="utf-8")
                start = source.index('std::cerr << "' + diagnostic + ' refused: "')
                refused = source[start:]
                catch = refused.index("catch (...)")
                reason = cpp_block(refused[catch:], "catch (...)")
                self.assertIn("refusal is already on stderr", reason)
                self.assertIn("must not", reason)
                self.assertIn("prevent returning status 1", reason)
                self.assertLess(refused.index('"failure.json"'), catch)
                self.assertRegex(refused[refused.index(reason, catch) + len(reason):],
                                 r'^\s*\}?\s*return 1;')

    def test_publication_rollback_exception_has_a_nothrow_cleanup_reason(self):
        source = (ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp").read_text(
            encoding="utf-8")
        destructor = cpp_block(source, "~NewFilePublication()")
        reason = cpp_block(destructor, "catch (const std::exception&)")
        self.assertIn("must not throw during stack unwinding", reason)
        self.assertIn("artifact that cannot be removed", reason)
        self.assertIn("descriptor and temporary cleanup continue", reason)
        self.assertLess(destructor.index(reason), destructor.index("::close(m_descriptor)"))
        self.assertLess(destructor.index("::close(m_descriptor)"),
                        destructor.index("RemoveTemporaryFile(m_temp)"))

    def test_viewport_instance_builder_borrows_the_prefab_and_retains_each_instance(self):
        source = compact_cpp((ROOT / "tools/static_preview/ViewportServe.cpp")
                             .read_text(encoding="utf-8"))
        # Borrowing removes one shared ownership increment/decrement per rebuild;
        # every output instance must still retain its own shared ownership.
        signature = ("std::vector<StaticInstanceDescription>Instances(constJson&state,"
                     "conststd::shared_ptr<constStaticPrefab>&prefab)")
        instances = cpp_block(source, signature)
        self.assertIn("instance.prefab=prefab;", instances)
        self.assertLess(source.index("Instances(state,candidate)"),
                        source.index("prefab=std::move(candidate);"))


class RegionalEnergySourceContract(unittest.TestCase):
    def test_energy_ownership_reads_only_overlapping_pages_without_serialization(self):
        source = compact_cpp((ROOT / "src/luminumbra_common/fields/EnergyFieldState.cpp")
                             .read_text(encoding="utf-8"))
        owns = source[source.index("boolEnergyFieldState::OwnsRegion("):
                      source.index("std::stringEnergyFieldState::RegionBytes(")]
        for forbidden in ("RegionBytes(", "CanonicalBytes(", "ostringstream", ":m_pages)"):
            self.assertNotIn(forbidden, owns)
        for required in ("OwnerOfCell(cx,cz)==owner", "cell_range(owner.x)",
                         "cell_range(owner.z)", "if(x0>=x1||z0>=z1)returnfalse;",
                         "RegionalFloorDiv(z0,kEnergyPageCells)",
                         "RegionalFloorDiv(z1-1,kEnergyPageCells)",
                         "RegionalFloorDiv(x0,kEnergyPageCells)",
                         "RegionalFloorDiv(x1-1,kEnergyPageCells)",
                         "m_pages.find(PackPageKey(",
                         "static_cast<std::uint64_t>(offset+end_x)*"
                         "static_cast<std::uint64_t>(m_channels)",
                         "static_cast<std::uint64_t>(page->second.values.size())",
                         "page->second.values[static_cast<std::size_t>(i)]!=0"):
            self.assertIn(required, owns)

    def test_regional_energy_stages_participating_pages_and_reuses_diffusion_values(self):
        source = compact_cpp((ROOT / "src/luminumbra_common/fields/EnergyFieldState.cpp")
                             .read_text(encoding="utf-8"))
        tick = source[source.index("boolEnergyFieldState::TickRegional("):]
        self.assertIn("EnergyFieldStatestaged(m_channels);", tick)
        self.assertNotIn("staged=*this", tick)
        self.assertIn("for(constautoowner:firing)", tick)
        self.assertIn("RegionalCellRange(owner.x)", tick)
        self.assertIn("if(present(px,pz)&&present(npx,npz))", tick)
        allocation = tick.index("next.emplace(key,std::vector<std::int32_t>(")
        sweep = tick.index("for(intiteration=0;!next.empty()&&iteration<kEnergyDiffuseIterations;")
        self.assertLess(allocation, sweep)
        self.assertIn("constauto&snapshot=staged.m_pages;", tick[sweep:])
        self.assertNotIn("constautosnapshot=staged.m_pages;", tick)
        self.assertNotIn("next.emplace(", tick[sweep:])
        self.assertIn("RegionalRecordFits(&staged)", tick)
        self.assertIn("m_pages.insert(std::move(node))", tick)

    def test_energy_admission_reuses_immutable_page_facts_and_invalidates_every_writer(self):
        source = compact_cpp((ROOT / "src/luminumbra_common/fields/EnergyFieldState.cpp")
                             .read_text(encoding="utf-8"))
        facts = source[source.index("EnergyFieldState::Page::regional_facts("):
                       source.index("std::stringEnergyFieldState::RegionBytes(")]
        self.assertLess(facts.index("if(regional_summary)return*regional_summary;"),
                        facts.index("i<values.size()"))
        for guard in ("channels>=1&&channels<=64", "px>=-43691&&px<=43690",
                      "pz>=-43691&&pz<=43690", "if(!ValidEnergyOwner(owner))",
                      "facts.owner_count==facts.owners.size()", "facts.record_bytes>kMaxRegionalRecordBytes",
                      "token_bytes>kMaxRegionalRecordBytes-facts.record_bytes"):
            self.assertIn(guard, facts)
        self.assertIn("regional_summary=facts;return*regional_summary;", facts)
        for begin, end in (("EnergyFieldState::Page&EnergyFieldState::EnsurePage(",
                            "voidEnergyFieldState::CatchUpWindowPages()"),
                           ("voidEnergyFieldState::CatchUpWindowPages()",
                            "std::uint64_tEnergyFieldState::ApplyDeposits()"),
                           ("voidEnergyFieldState::DecayAndDiffuseWindow()",
                            "voidEnergyFieldState::StampWindowPages()"),
                           ("voidEnergyFieldState::NormalizeAllPages()",
                            "std::stringEnergyFieldState::SerializeRecord(")):
            self.assertIn("regional_summary.reset();", source[source.index(begin):source.index(end)])
        tick = source[source.index("boolEnergyFieldState::TickRegional("):]
        stage = tick[tick.index("constautostage_page="):tick.index("std::set<std::pair<RegionKey,std::int64_t>>touched;")]
        self.assertIn("existing->second.regional_summary.reset();", stage)
        self.assertIn("page.regional_summary.reset();", stage)
        owners = source[source.index("boolEnergyFieldState::ValidateRegionalOwners("):
                        source.index("boolEnergyFieldState::TickRegional(")]
        self.assertIn("page.regional_facts(key,m_channels)", owners)
        self.assertIn("if(!facts.valid)returnfalse;", owners)
        self.assertIn("!records.contains(facts.owners[i])||!ages.contains(facts.owners[i])", owners)
        self.assertNotIn("page.values", owners)
        capacity = source[source.index("boolEnergyFieldState::RegionalRecordFits("):
                          source.index("boolEnergyFieldState::DeserializeRegionalRecord(")]
        self.assertIn("constauto&facts=page.regional_facts(key,m_channels);", capacity)
        self.assertIn("if(!facts.valid)returnfalse;", capacity)
        self.assertIn("constautocount=facts.record_bytes;", capacity)
        self.assertIn("count>kMaxRegionalRecordBytes-bytes", capacity)
        self.assertNotIn("page.values", capacity)

    def test_energy_region_hash_projects_at_most_nine_pages_in_canonical_order(self):
        source = compact_cpp((ROOT / "src/luminumbra_common/fields/EnergyFieldState.cpp")
                             .read_text(encoding="utf-8"))
        region = source[source.index("std::stringEnergyFieldState::RegionBytes("):
                        source.index("std::stringEnergyFieldState::CanonicalRegionalBytes()")]
        for required in ("if(!ValidEnergyOwner(owner))return{};", "std::array<std::int64_t,9>keys{};",
                         "RegionalCellRange(owner.x)", "RegionalCellRange(owner.z)",
                         "FloorDiv(end_x-1,kEnergyPageCells)", "FloorDiv(end_z-1,kEnergyPageCells)",
                         "constautosorted_count=(std::min)(key_count,keys.size());",
                         "for(std::size_ti=1;i<sorted_count;++i)",
                         "constautokey=keys[i];autoposition=i;",
                         "while(position>0&&key<keys[position-1])",
                         "keys[position]=keys[position-1];--position;",
                         "keys[position]=key;",
                         "page_index<sorted_count",
                         "constautofound=m_pages.find(key);", "if(found==m_pages.end())continue;",
                         "OwnerOfCell(static_cast<int>(cx),static_cast<int>(cz))!=owner"):
            self.assertIn(required, region)
        self.assertNotIn(":m_pages)", region)
        self.assertNotIn("std::sort(", region)


    def test_regional_codec_keeps_legacy_phase_and_admission_separate(self):
        source = compact_cpp((ROOT / "src/luminumbra_common/fields/EnergyFieldState.cpp")
                             .read_text(encoding="utf-8"))
        legacy = source[source.index("std::stringEnergyFieldState::SerializeRecord("):
                        source.index("voidEnergyFieldState::ResetEmptyAtTick(")]
        for required in ("m_channels>kEnergyRecordChannels", "autonormalized=*this;",
                         "normalized.NormalizeAllPages();", "normalized.m_pages.size()>kEnergyWritePages",
                         "bytes.size()>kEnergyWriteRecordBytes", "remaining>kEnergyCadenceTicks"):
            self.assertIn(required, legacy)
        self.assertLess(legacy.index("bytes.size()>kEnergyWriteRecordBytes"),
                        legacy.index("m_pages=std::move(normalized.m_pages)"))
        regional = source[source.index("std::stringEnergyFieldState::SerializeRegionalRecord()const"):
                          source.index("boolEnergyFieldState::RegionalRecordFits(")]
        self.assertIn('out+="EFS1";AppendRegionalInteger(out,m_channels);out+="0\\n";', regional)
        self.assertNotIn("NormalizeAllPages", regional)
        decode = source[source.index("boolEnergyFieldState::DeserializeRegionalRecord("):
                        source.index("boolEnergyFieldState::ValidateRegionalOwners(")]
        self.assertIn("phase!=0", decode)
        self.assertLess(decode.index("staged.SerializeRegionalRecord()!=record"),
                        decode.index("m_pages.swap(staged.m_pages)"))

    def test_scalar_diffusion_empty_gate_preserves_the_existing_exchange(self):
        source = compact_cpp((ROOT / "src/luminumbra_common/fields/ScalarFieldDiffusion.cpp")
                             .read_text(encoding="utf-8"))
        header = compact_cpp((ROOT / "src/luminumbra_common/fields/ScalarFieldDiffusion.h")
                             .read_text(encoding="utf-8"))
        self.assertIn("constEdgeGate&gate);", header)
        self.assertNotIn("constEdgeGate&gate={}", header)
        self.assertIn("if(!can_exchange(lhs,rhs)||!admitted(lhs,rhs))", header)
        self.assertIn("admits(lhs%width_,lhs/width_,rhs%width_,rhs/width_)", header)
        self.assertIn("returndiffuse<EdgeGate>(iterations,diffusion_rate,gate);", source)


class StreamingLifecycleSourceContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.world = compact_cpp((ROOT / "src/luminumbra_common/systems/SHIELD_WorldSystem.cpp")
                                .read_text(encoding="utf-8"))
        cls.index = compact_cpp((ROOT / "src/luminumbra_common/world/ActivationResidencyIndex.h")
                                .read_text(encoding="utf-8"))
        cls.native = (ROOT / "test/common/ActivationResidencyIndex_test.cpp").read_text(encoding="utf-8")

    def test_meshing_reuses_anchor_chunks_and_one_nearest_distance(self):
        update = cpp_block(self.world, "voidSHIELD_WorldSystem::update(entt::registry&registry,"
                           "conststd::vector<Vec3>&anchor_positions,")
        candidate = cpp_block(update, "constautocollect_candidate=")
        self.assertNotIn("world_to_chunk_coords(", candidate)
        self.assertEqual(candidate.count("horizontal_distance_sq("), 1)
        self.assertIn("distance_sq", candidate[candidate.index("meshing_candidates.push_back("):])

    def test_both_census_boundaries_read_exact_transition_counts(self):
        update = cpp_block(self.world, "voidSHIELD_WorldSystem::update(entt::registry&registry,"
                           "conststd::vector<Vec3>&anchor_positions,")
        before = update[update.index("m_last_streaming_budget_stats.active_chunks_before="):]
        before = before[:before.index("_dbg_split(")]
        after = update[update.index("m_last_streaming_budget_stats.active_chunks_after="):]
        after = after[:after.index("m_streaming_telemetry_stats.generation_batches=")]
        for boundary in (before, after):
            self.assertEqual(boundary.count("streaming_lifecycle_counts()"), 1)
            self.assertNotIn("for(", boundary)
        read = cpp_block(self.world, "SHIELD_WorldSystem::streaming_lifecycle_counts()")
        self.assertIn("#ifndefNDEBUG", read)
        self.assertIn("assert(counts==expected)", read)
        self.assertIn("pending_lod.load(std::memory_order_acquire)>=0", read)
        # The debug oracle samples one call per window, alternating boundaries,
        # and always checks the first call.
        self.assertIn("constexprstd::uint64_tkLifecycleOracleCadence=64;",
                      compact_cpp((ROOT / "src/luminumbra_common/systems/SHIELD_WorldSystem.h")
                                  .read_text(encoding="utf-8")))
        self.assertIn("call%kLifecycleOracleCadence!=(call/kLifecycleOracleCadence)%2u", read)
        self.assertLess(read.index("#ifndefNDEBUG"), read.index("m_lifecycle_oracle_calls++"))
        for match in re.finditer(r"(chunk|item\.chunk)->pending_lod\.store\([^;]+;", self.world):
            self.assertTrue(self.world[match.end():].startswith(
                "m_activation_index.observe_lifecycle(*" + match[1] + ");"))
        state = cpp_block(self.world, "voidSHIELD_WorldSystem::set_renderable_chunk_state(")
        self.assertIn("chunk.set_state(state)", state)
        self.assertNotIn("m_activation_index", state)
        self.assertIn("observe_lifecycle(*chunk)", cpp_block(self.index, "voidinsert("))
        self.assertIn("adjust_lifecycle(previous->second.mask,false)",
                      cpp_block(self.index, "voiderase("))
        self.assertIn("m_lifecycle_counts={}", cpp_block(self.index, "voidclear()"))
        self.assertIn("++m_counters.lifecycle_chunk_visits", self.index)
        read_index = cpp_block(self.index, "constLifecycleCounts&lifecycle_counts()")
        self.assertIn("for(constautoid:m_pending_lifecycle)", read_index)
        self.assertNotIn("resident_columns()", read_index)
        self.assertNotIn(":m_columns)", read_index)
        self.assertIn("TEST(ActivationResidencyIndex, SettledLifecycleReadsVisitOnlyChangedResidents)",
                      self.native)

    def test_equivalence_and_worker_handoff_use_registered_production_paths(self):
        # The native old/new oracle must exercise the production census reads,
        # not only a standalone model that would leave the old full walks live.
        self.assertEqual(self.world.count("streaming_lifecycle_counts()"), 3)
        case = cpp_block(compact_cpp(self.native),
                         "TEST(ActivationResidencyIndex,LifecycleCensusPreservesScriptedSelectionAndOrder)")
        for expression in ("FullScan(world,anchors,2)", "ExpectLifecycleStats(world)",
                           "world.generation_queue_prefix(1024)",
                           "expected[index].coords", "lifecycle_snapshots"):
            self.assertIn(expression, case)
        self.assertIn("LifecycleTransitionsMatchCensusIncludingReplacementAndStaleWork", self.native)
        self.assertIn("DirectStateWritersCoalesceAndRefusalsLeaveCensusUnchanged", self.native)
        chunk = compact_cpp((ROOT / "src/luminumbra_common/world/Chunk.h").read_text(encoding="utf-8"))
        chunk_source = compact_cpp((ROOT / "src/luminumbra_common/world/Chunk.cpp")
                                   .read_text(encoding="utf-8"))
        setter = cpp_block(chunk, "voidset_state(")
        self.assertIn("m_state.store(new_state,std::memory_order_release);"
                      "notify_lifecycle_change();", setter)
        transition = cpp_block(chunk_source, "boolChunk::try_set_state(")
        self.assertIn("std::memory_order_acq_rel,std::memory_order_acquire));"
                      "notify_lifecycle_change();returntrue;", transition)
        self.assertIn("m_lifecycle_changes->take(m_pending_lifecycle)", self.index)
        ready = cpp_block(self.world, "Core::StepsSHIELD_WorldSystem::PrepareSurfaceNear(")
        self.assertIn("set_renderable_chunk_state(*chunk,ChunkState::Meshing)", ready)
        self.assertIn("set_renderable_chunk_state(*chunk,ChunkState::Ready)", ready)
        worker = cpp_block(ready, "build_jobs.emplace_back([this,build_chunk,seed_inputs]()")
        self.assertNotIn("observe_lifecycle", worker)
        # Collision publication refreshes the candidate index on the host thread,
        # after the workers finish; workers must still only enqueue state changes.
        self.assertEqual(ready.count("m_activation_index.observe_collision(*chunk);"), 1)
        self.assertLess(ready.index("for(auto&job:build_jobs){co_yieldCore::Steps::Pause{};"
                                   "if(stop.stop_requested())break;job();++completed_builds;}"),
                        ready.index("m_activation_index.observe_collision(*chunk);"))
        collision = ready[ready.index("std::size_tcollision_count=0;"):]
        self.assertIn("m_activation_index.observe_collision(*chunk);", collision)
        self.assertNotIn("observe_lifecycle", collision)
        observe = cpp_block(self.index, "voidobserve_collision(")
        self.assertIn("resident->second.chunk!=&chunk", observe)
        self.assertNotIn("adjust_lifecycle", observe)
        self.assertNotIn("lifecycle_chunk_visits", observe)
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("common/ActivationResidencyIndex_test.cpp", cmake)


class ChunkStateSourceContract(unittest.TestCase):
    def test_state_access_has_no_mutex_acquisitions(self):
        header = compact_cpp((ROOT / "src/luminumbra_common/world/Chunk.h")
                             .read_text(encoding="utf-8"))
        source = compact_cpp((ROOT / "src/luminumbra_common/world/Chunk.cpp")
                             .read_text(encoding="utf-8"))
        self.assertIn("std::atomic<ChunkState>m_state;", header)
        self.assertNotIn("m_state_mutex", header + source)
        getter = cpp_block(header, "ChunkStateget_state()const")
        self.assertIn("m_state.load(std::memory_order_acquire)", getter)
        transition = cpp_block(source, "boolChunk::try_set_state(")
        self.assertIn("m_state.load(std::memory_order_acquire)", transition)
        self.assertIn("m_state.compare_exchange_weak(", transition)
        for body in (getter, cpp_block(header, "voidset_state("), transition):
            self.assertNotIn("LUMIN_PROFILE_LOCK", body)
            self.assertNotIn("lock_guard", body)

    def test_chunk_header_does_not_include_logging(self):
        header = (ROOT / "src/luminumbra_common/world/Chunk.h").read_text(encoding="utf-8")
        self.assertNotRegex(header, r'#\s*include\s*[<"](?:[^">]*/)?Log\.h[">]')


if __name__ == "__main__":
    unittest.main()
