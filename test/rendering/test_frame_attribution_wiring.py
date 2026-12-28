"""Guard production attribution wiring beyond the pure bucket/count tests."""

from pathlib import Path
import ast
import hashlib
import itertools
import json
import math
import os
import re
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/ci"))
from hang_guard import HANG_GUARD_SECONDS  # noqa: E402


CLIENT = ROOT / "src/luminumbra_client"


def read(path):
    return path.read_text(encoding="utf-8")


def compact(text):
    return re.sub(r"\s+", " ", text).strip()


def mask_cpp(text):
    """Preserve offsets while masking comments, quoted literals and C++ raw strings."""
    return re.sub(
        r'//[^\n]*|/\*.*?\*/|R"(?P<delimiter>[^ ()\\\t\r\n]{0,16})\(.*?\)(?P=delimiter)"|'
        r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
        lambda match: " " * len(match.group()), text, flags=re.S,
    )


def cpp_functions(masked):
    """Walk brace depth; nested blocks and lambdas belong to the outer named function.

    Each returned range includes the signature and constructor initializer list.
    Class scopes qualify inline methods; namespace scopes do not affect registry names.
    The walk and its prefix scans are bounded by the source file's byte length.
    """
    scopes = []
    functions = []
    boundary = 0
    active = None
    for token in re.finditer(r"[{};]", masked):
        position = token.start()
        if token.group() == "{":
            prefix = masked[boundary:position]
            scope_name = None
            function = None
            if active is None:
                class_match = re.search(r"\b(?:class|struct)\s+([\w:]+)[^;{}()]*$", prefix)
                signature = re.search(r"(?<![\w:])((?:\w+::)*~?\w+)\s*\(", prefix)
                if class_match:
                    scope_name = class_match[1]
                elif signature and signature[1] not in (
                        "if", "for", "while", "switch", "catch", "static_assert", "decltype"):
                    name = signature[1]
                    classes = [entry[0] for entry in scopes if entry[0]]
                    if "::" not in name and classes:
                        name = "::".join((*classes, name))
                    function = [name, boundary + signature.start(), position, None]
                    functions.append(function)
                    active = function
            scopes.append((scope_name, function))
        elif token.group() == "}" and scopes:
            _, function = scopes.pop()
            if function is not None:
                function[3] = position
                active = None
        boundary = position + 1
    return [entry for entry in functions if entry[3] is not None]


def program_creation_sites(source):
    """Find creation calls, excluding factory declarations/definitions themselves."""
    masked = mask_cpp(source)
    functions = cpp_functions(masked)
    pattern = re.compile(
        r"std\s*::\s*make_unique\s*<\s*(?:Rendering\s*::\s*)?(?:Shader|StaticDrawPass)\s*>\s*\("
        r"|\b(?:CreateCachedComputeProgram|create_compute_program|compile_compute|compile_compute_program)\s*\("
        r"|\bAttributedGl\s*::\s*CreateProgram\s*\(\s*glCreateProgram\b"
    )
    hits = list(pattern.finditer(masked))
    # A Shader value member also compiles when its constructor initializer runs.
    # Discover member names from class declarations rather than pinning 'shader'.
    members = re.findall(r"\b(?:Rendering::)?Shader\s+(\w+)\s*;", masked)
    for member in members:
        hits.extend(re.finditer(r"(?::|,)\s*(" + re.escape(member) + r")\s*\(", masked))
    sites = []
    for hit in sorted(hits, key=lambda match: match.start()):
        owner = next((entry for entry in functions if entry[1] <= hit.start() < entry[3]), None)
        if owner is None:
            # Forward declarations have no function body and do not create programs.
            if (re.search(r"(?:AttributedGl::Program|Rhi::Program|ComputeProgramResult)\s+$", masked[:hit.start()]) and
                    re.match(r"\([^;{}]*\)\s*;", masked[masked.index("(", hit.start()):])):
                continue
            sites.append(("<global>", hit.start()))
            continue
        # A function's own name in its signature is a definition, not a call.
        if hit.start() < owner[2] and hit.group().split("(")[0].strip() == owner[0].split("::")[-1]:
            continue
        sites.append((owner[0], hit.start()))
    return sites


def block(text, marker):
    """Extract balanced C++ braces, ignoring comments and string literals."""
    masked = mask_cpp(text)
    start = masked.index("{", text.index(marker))
    depth = 1
    for index in range(start + 1, len(masked)):
        if masked[index] == "{":
            depth += 1
        elif masked[index] == "}":
            depth -= 1
            if depth == 0:
                return text[start + 1:index]
    raise AssertionError(f"Unclosed block: {marker}")


def cpp_expression(expression, **bindings):
    """Evaluate only scalar production predicates, without executing native code."""
    names = {}
    for index, (name, value) in enumerate(sorted(bindings.items(), key=lambda item: -len(item[0]))):
        token = f"value_{index}"
        expression = re.sub(r"(?<![\w.])" + re.escape(name) + r"(?![\w.])", token, expression)
        names[token] = value
    expression = expression.replace("&&", " and ").replace("||", " or ")
    expression = re.sub(r"!(?!=)", " not ", expression).replace("/", "//")
    expression = compact(re.sub(r"(?<=\d)'(?=\d)", "", expression))
    tree = ast.parse(expression, mode="eval")
    allowed = (ast.Expression, ast.BoolOp, ast.And, ast.Or, ast.UnaryOp, ast.Not,
               ast.BinOp, ast.Add, ast.Sub, ast.Mult, ast.FloorDiv, ast.Mod,
               ast.Compare, ast.Eq, ast.NotEq, ast.Lt, ast.LtE, ast.Gt, ast.GtE,
               ast.Name, ast.Load, ast.Constant)
    if any(not isinstance(node, allowed) for node in ast.walk(tree)):
        raise AssertionError(f"Unsupported scalar expression: {expression}")
    return eval(compile(tree, "<production predicate>", "eval"), {"__builtins__": {}}, names)


GL_GEN_KINDS = {'Buffers': 'GL_BUFFER', 'Textures': 'GL_TEXTURE', 'Framebuffers': 'GL_FRAMEBUFFER',
                'VertexArrays': 'GL_VERTEX_ARRAY', 'Renderbuffers': 'GL_RENDERBUFFER',
                'Queries': 'GL_QUERY'}


def call_arguments(text, open_at):
    depth = 0
    for index in range(open_at, len(text)):
        depth += (text[index] == '(') - (text[index] == ')')
        if depth == 0:
            return text[open_at + 1:index]
    return text[open_at + 1:]


def unbound_gen_labels(sources):
    """Keys of glGen* names that are labelled before any bind creates the object.

    glGen* only reserves a name: glIs* stays false and label_gl_object skips it
    until a bind (or glBeginQuery / glQueryCounter) creates the object. glCreate*
    objects exist at once and are not looked at. A bind counts when it names the
    object directly, or when a helper that binds receives the object or its owner.
    Labels issued from another function are pinned by the allocation test.
    """
    masked_sources = {name: mask_cpp(text) for name, text in sources.items()}
    bind = r'\bgl(?:Bind\w*|BeginQuery\w*|QueryCounter)\('

    def binding_offsets(text, destination):
        alternatives = [re.escape(destination)]
        owner = re.split(r'\.|->', destination)[:-1]
        if owner:
            alternatives.append(r'(?:\.|->)'.join(re.escape(part) for part in owner))
        token = r'(?<![\w.>])(?:' + '|'.join(alternatives) + r')(?![\w.\[])'
        found = [m.start() for m in re.finditer(bind + r'[^;]*?' + token, text)]
        for call in re.finditer(r'\b(\w+)\s*\(', text):
            callee = call.group(1)
            if callee.startswith('gl') or callee in ('if', 'while', 'for', 'switch', 'sizeof'):
                continue
            if not re.search(token, call_arguments(text, call.end() - 1)):
                continue
            for other_name, other in sources.items():
                for definition in re.finditer(r'\b' + callee + r'\s*\([^;{}]*\)\s*(?:const\s*)?\{',
                                              masked_sources[other_name]):
                    if re.search(bind, block(other, definition.group())):
                        found.append(call.start())
        return found

    def leaves_scope(text, begin):
        depth = 0
        for char in text[begin:]:
            depth += (char == '{') - (char == '}')
            if depth < 0:
                return True
        return False

    unbound = set()
    for name, masked in masked_sources.items():
        for site in re.finditer(r'glGen(Buffers|Textures|Framebuffers|VertexArrays|Renderbuffers|Queries)'
                                r'\(([^;]+)\);', masked):
            kind, arguments = site.groups()
            destination = compact(arguments.split(',')[-1]).removeprefix('&')
            end = masked.find('\n}\n', site.end())
            end = end if end >= 0 else len(masked)
            label = re.search(r'(?:label_gl_object|LabelGlObject)\(\s*(?:' + GL_GEN_KINDS[kind] +
                              r'|(?:\w+::)*kLabel\w+),\s*' + re.escape(destination) + r'\s*,',
                              masked[site.end():end])
            if not label:
                continue
            before = masked[site.end():site.end() + label.start()]
            if not [at for at in binding_offsets(before, destination) if not leaves_scope(before, at)]:
                unbound.add((name, kind, destination))
    return unbound


class CaptureGateEvaluation:
    """Interpret the shipping scalar gate; this does not execute C++ or GL."""

    def __init__(self):
        self.source = block(read(CLIENT / "app/MenuSceneSchedule.h"), "class MenuCaptureGate")
        self.state = {}
        for name, assigned, braced in re.findall(
                r"(?:Time|std::size_t|bool) (\w+)(?:\s*=\s*([^;]+)|\{([^}]*)\});",
                self.source[self.source.index("private:"):]):
            expression = assigned or braced or "0"
            self.state[name] = cpp_expression(expression, true=True, false=False)

    def call(self, method, **inputs):
        body = block(self.source, method)
        body = re.sub(r"std::chrono::seconds\{(\d+)\}", r"\1", body)
        statement = re.compile(
            r"if\s*\(([^()]*)\)\s*return\s+([^;]+);|"
            r"return\s+([^;]+);|(\w+)\s*=\s*([^;]+);"
        )
        position = 0
        for match in statement.finditer(body):
            if body[position:match.start()].strip():
                raise AssertionError("Unsupported production gate control flow")
            position = match.end()
            condition, guarded_return, returned, name, assigned = match.groups()
            values = dict(self.state, **inputs, true=True, false=False)
            if assigned is not None:
                self.state[name] = cpp_expression(assigned, **values)
            elif condition is None or cpp_expression(condition, **values):
                expression = guarded_return if condition is not None else returned
                if expression.startswith("Result::"):
                    return expression.removeprefix("Result::")
                return cpp_expression(expression, **values)
        if body[position:].strip():
            raise AssertionError("Incomplete production gate control flow")
        return None

    def arm(self, now=0, index=0, thumbnail=False):
        return self.call("bool arm(", now=now, index=index, thumbnail=thumbnail)

    def decide(self, now, settled=False, drawable=True, content_ready=True):
        return self.call("Result decide(", now=now, settled=settled,
                         drawable=drawable, content_ready=content_ready)


class MenuCaptureEvaluation:
    """Trace production capture predicates, including the pre-deadline path.

    This scalar policy evaluation supplies render/readiness observations. It is
    not a renderer, and provides no native screenshot qualification.
    """

    def __init__(self, live=False):
        source = read(CLIENT / "app/MenuScreens.cpp")
        self.menu = block(source, "void RenderMenuScreens(")
        self.gate = CaptureGateEvaluation() if "if (!PrepareMenuCapture(" in self.menu else None
        self.live = live
        self.count = 0
        self.start = None
        regular = re.sub(r"//[^\n]*", "", block(self.menu, "else if (app.capture.ui_screenshot_settle <"))
        self.admission = re.fullmatch(r"\s*if \((.*?)\)\s*"
                                      r"\+\+app.capture.ui_screenshot_settle;\s*", regular, re.S).group(1)
        self.required = int(re.search(r"else if \(app.capture.ui_screenshot_settle < (\d+)\)", self.menu).group(1))
        self.content = re.search(r"const bool content_ready\s*=\s*(.*?);", source, re.S)

    def frame(self, now, rendered=False, preview=True, ready=False,
              drawable=True, failed=False, document=True, index=0, source_failed=False,
              candidate_ready=None):
        if self.start is None:
            self.start = now
        if self.gate:
            if self.gate.arm(now, index=index):
                self.count = 0
                self.start = now
            if self.gate.decide(now) == "TimedOut":
                return "TimedOut"
        values = dict(scene_rendered=rendered, scenic=False, previewActive=preview)
        if self.live:
            live = block(self.menu, "if (preview_live_screen)")
            live = live[live.index("const bool world_ready"):]
            reset = re.search(r"if \((.*?)\)\s*app.capture.ui_preview_settle_after_ready = 0;", live, re.S).group(1)
            increment = re.search(r"else if \((.*?)\)\s*\+\+app.capture.ui_preview_settle_after_ready;", live, re.S).group(1)
            values["world_ready"] = ready
            if cpp_expression(reset, **values):
                self.count = 0
            elif cpp_expression(increment, **values):
                self.count += 1
            expressions = dict(re.findall(r"const bool (settled|timed_out) = (.*?);", live, re.S))
            constants = dict((name, float(number)) for name, number in re.findall(
                r"constexpr (?:double|int) (\w+) =\s*(\d+(?:\.\d+)?);", live))
            values.update(constants)
            values.update({"app.capture.ui_preview_settle_after_ready": self.count,
                           "waited_s": now - self.start})
            for name in ("settled", "timed_out"):
                values[name] = cpp_expression(expressions[name], **values)
            requested = cpp_expression(re.search(r"ready_to_capture = (.*?);", live, re.S).group(1), **values)
        else:
            requested = self.count >= self.required
            if not requested and cpp_expression(self.admission, **values):
                self.count += 1
        content_ready = True
        if self.content:
            content_ready = cpp_expression(self.content.group(1), **{
                "previewState.capture_document_ready": document,
                "app.menu.menu_backdrop_active": False, "scenic": False,
                "app.menu.live_background": True,
                "expects_preview": preview, "previewActive": preview,
                "worldgenPreview": preview, "worldgenPreview->world_ready()": ready,
                "worldgenPreview->candidate_ready()": ready if candidate_ready is None else candidate_ready,
                "worldgenPreview->last_build_failed()": failed,
                "previewState.candidate_source_failed": source_failed})
            if not content_ready or not drawable:
                self.count = 0
                requested = False
        if self.gate:
            return self.gate.decide(now, settled=requested, drawable=drawable,
                                    content_ready=content_ready)
        return "Ready" if requested else "Waiting"


class FarWorldProfilerCaptureWiring(unittest.TestCase):
    def test_missing_capture_is_distinct_from_captured_nonadvancement(self):
        profiler = block(read(CLIENT / "app/DebugOverlays.cpp"), "void DrawGpuProfilerContents(")
        frame = profiler[profiler.index("if (!fw.captured)"):profiler.index("const auto budget_display")]
        self.assertIn('"Frame streaming work unavailable (snapshot unavailable)."',
                      block(frame, "if (!fw.captured)"))
        self.assertIn('"Frame streaming work unavailable (no Ladder advancement)."',
                      block(frame, "else {"))
        condition = re.search(r"else if \((.*?)\) \{", frame).group(1)
        for captured, advanced, ladder in itertools.product((False, True), repeat=3):
            with self.subTest(captured=captured, advanced=advanced, ladder=ladder):
                work = cpp_expression(condition, **{
                    "fw.advanced": advanced, "fw.selection.effective": int(ladder),
                    "selection.effective": int(ladder), "FarWorldMode::Ladder": 1})
                actual = "unavailable" if not captured else "work" if work else "no advancement"
                expected = ("unavailable" if not captured else
                            "work" if advanced and ladder else "no advancement")
                self.assertEqual(actual, expected)

        missing_tier = block(profiler, "if (!tier_display.diagnostic)")
        self.assertIn('"(snapshot unavailable)."', block(missing_tier, "if (!fw.captured)"))
        self.assertNotIn("snapshot unavailable", block(missing_tier, "else {"))
        self.assertIn("continue;", missing_tier)
        # Missing captures cannot reach the per-tier no-advancement message,
        # including when stale tier/pool values happen to be present.
        projection = block(read(CLIENT / "rendering/FarWorldBudgetDisplay.h"),
                           "ProjectFarWorldBudgetDisplay(")
        self.assertIn("if (!snapshot.captured) return display;", compact(projection))
        self.assertLess(projection.index("if (!snapshot.captured)"),
                        projection.index("display[i].diagnostic ="))


class PlayerControllerRelease(unittest.TestCase):
    """Leaving a world hands the camera back before the player goes away."""

    def setUp(self):
        self.main = read(CLIENT / "main_client.cpp")

    def solo_quit(self):
        callback = block(self.main, "WirePauseMenu(window, *g_uiManager, [&]")
        self.assertIn("together->Leave();", block(callback, "if (gameSession.visiting())"))
        return block(callback, "} else {")

    def test_release_leaves_the_free_camera_before_the_player_is_destroyed(self):
        release = compact(block(self.main, "auto release_player_controller ="))
        self.assertIn("if (g_camera) g_app.hud.freeCamera.Exit(*g_camera); "
                      "inputCallbackBindings.localBody = nullptr; "
                      "g_localPlayer.reset();", release)

    def test_release_drops_the_look_before_the_player_is_destroyed(self):
        release = compact(block(self.main, "auto release_player_controller ="))
        reset = ("look_follower.restart(); "
                 "renderPipeline.set_look(look_follower.update({}, 0.0)); "
                 "look_follower.restart(); if (g_localPlayer) {")
        self.assertIn(reset, release)

    def test_quit_to_menu_releases_the_player_before_the_menu_preview(self):
        quit_body = self.solo_quit()
        self.assertLess(quit_body.index("release_player_controller();"),
                        quit_body.index("GameState::MAIN_MENU"))

    def test_weather_pipeline_retains_payload_and_reenables_driven_classification(self):
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        direct = block(pipeline, "void RenderPipeline::set_weather(")
        direct = compact(re.sub(r"//[^\n]*", "", direct))
        self.assertEqual(direct, "m_weather_type = type; "
                         "m_weather_intensity = std::clamp(intensity, 0.0f, 1.0f); "
                         "m_weather_state.driven = false;")
        driven = compact(block(pipeline, "void RenderPipeline::set_weather_state("))
        self.assertIn("m_weather_state = state; m_weather_state.driven = true;", driven)
        self.assertIn("const auto classification = ClassifyWeatherState(m_weather_state); "
                      "m_weather_type = classification.type; "
                      "m_weather_intensity = classification.intensity;", driven)

    def test_save_refusals_keep_the_player_and_free_camera(self):
        quit_body = self.solo_quit()
        retirement = quit_body.index("release_player_controller();")
        self.assertIn("return;", block(quit_body, "if (!gameSession->SaveWorld())"))
        self.assertLess(quit_body.index("if (!gameSession->SaveWorld())"), retirement)
        guard = block(quit_body[:retirement], "if (!session_persistence_allowed())")
        self.assertEqual(compact(guard), "return;")

    def test_every_controller_retirement_uses_the_shared_release(self):
        # Includes quit, benchmark quit, immediate and staged load/create,
        # adopted-world refusal, rollback-to-menu and final shutdown.
        self.assertEqual(self.main.count("g_localPlayer.reset();"), 1)
        self.assertIn("release_player_controller();", self.solo_quit())
        for marker in ("auto finish_world_replacement =", "auto refuse_world_entry =",
                       "auto finish_world_entry =",
                       "auto drain_entry =", "auto return_entry_to_menu =",
                       "if (saved && main_menu)"):
            with self.subTest(site=marker):
                self.assertIn("release_player_controller();", block(self.main, marker))
        replacement = block(self.main, "auto finish_world_replacement =")
        self.assertIn("release_player_controller();", block(
            replacement, "if (gameSession->WorldRevision() != entry_world_revision)"))
        shutdown = self.main[self.main.index('trace_shutdown("world_save_finished")'):]
        self.assertIn("release_player_controller();", shutdown)

    def test_replacement_refusal_and_adoption(self):
        replacement = block(self.main, "auto finish_world_replacement =")
        condition = re.search(r"if \((.*)\)", replacement).group(1)
        for revision, releases in ((10, False), (11, True)):
            with self.subTest(revision=revision):
                self.assertEqual(bool(cpp_expression(condition, **{
                    "gameSession->WorldRevision()": revision, "entry_world_revision": 10})),
                    releases)


class NamedPassWiring(unittest.TestCase):
    """The inventory is derived from shipping enums and executors, not a fixed count."""

    def test_geometry_substeps_and_far_draws_have_named_scopes_and_resources(self):
        geometry = read(CLIENT / 'rendering/passes/GBufferPass.cpp')
        for suffix, group in (('chunks', 'terrain'), ('static_meshes', 'instanced_static_mesh'),
                              ('skinned_meshes', 'skinned_mesh')):
            body = block(geometry, f'void GBufferPass::geometry_pass_{suffix}(')
            with self.subTest(group=group):
                self.assertTrue(body.strip().startswith(f'PassGl::ScopedDebugGroup group("{group}")'))
        impostors = block(geometry, 'if (impostorsOn && !impostorInstances.empty())')
        self.assertTrue(impostors.strip().startswith('PassGl::ScopedDebugGroup impostor_group("tree_impostors")'))
        adapter = read(CLIENT / 'rendering/rhi/gl/GBufferDraw.cpp')
        self.assertIn('m_instances.create()', block(geometry, 'void GBufferPass::init_instanced_static_mesh('))
        for label in ('static_mesh.instance_matrices', 'static_mesh.instance_surfaces',
                      'tree_impostors.instances', 'tree_impostors.vao'):
            self.assertIn(f'"{label}"', block(adapter, 'void InstanceStreams::create('))
        for call in ("glDrawElementsInstanced", "glDrawElementsInstancedBaseInstance",
                     "glDrawArraysInstanced"):
            self.assertRegex(adapter, rf"AttributedGl::Submit\(\s*{call},")
        self.assertIn('m_palette.create()', block(geometry, 'void GBufferPass::init_skinned_mesh('))
        self.assertIn('"skinned_mesh.joint_palette"', block(adapter, 'void JointPalette::create('))
        far = read(CLIENT / 'rendering/FarLodSystem.cpp')
        terrain = far.index('Rhi::ScopedDebugGroup group("far_lod")')
        water = far.index('Rhi::ScopedDebugGroup water_group("far_water")', terrain)
        self.assertIn('pass.draw(region.terrain, region.element_count,', far[terrain:water])
        self.assertIn('pass.draw(region.water, region.water_element_count,', far[water:])
        adapter = read(CLIENT / 'rendering/rhi/gl/FarDraw.cpp')
        submit = block(adapter, "void FarRegionPass::draw(")
        self.assertRegex(submit, r'AttributedGl::Submit\(\s*glDrawElements,')
        self.assertIn("Rhi::make_far_volume_driver()", read(CLIENT / "rendering/RenderPipeline.cpp"))
        upload = read(CLIENT / 'rendering/rhi/gl/FarUpload.cpp')
        self.assertIn('label_prefix + ".water"', far)
        self.assertIn('region.water = Rhi::upload_far_region(', far)
        self.assertIn('label + ".vao"', upload)

    def test_paired_timing_tracks_the_normal_swap_and_rejects_software_timestamps(self):
        main = read(CLIENT / 'main_client.cpp')
        boundary = main.rindex('renderPipeline.end_gpu_pass_timing_presentation();')
        self.assertIn('attribution_frame + 1', main[boundary - 200:boundary])
        self.assertLess(boundary, main.index('++attribution_frame;'))
        pipeline = read(CLIENT / 'rendering/RenderPipeline.cpp')
        setup = block(pipeline, 'void RenderPipeline::set_gpu_pass_timing(')
        backend = read(CLIENT / 'rendering/rhi/gl/Timestamps.cpp')
        support = block(backend, 'bool Timestamps::supported()')
        # Per-frame benchmark timers must stay available on software GL (the
        # preview-frame perf job measures through llvmpipe). Only the paired
        # pass-timing ring refuses software timestamps.
        self.assertNotIn('IsSoftwareGlRenderer', support)
        probe = block(backend, 'bool Timestamps::software_renderer()')
        self.assertIn('IsSoftwareGlRenderer(identity(GL_VENDOR), identity(GL_RENDERER))', compact(probe))
        self.assertIn('const bool software = Rhi::Timestamps::software_renderer();', setup)
        self.assertIn('GpuPassTimingRing<Rhi::Timestamps>', setup)
        self.assertIn('m_pass_timing->initialize(true, !software)', setup)

    def test_scoped_passes_reach_the_paired_report_only_during_a_presentation(self):
        header = read(CLIENT / 'app/GpuPassTiming.h')
        extra = re.findall(r'"([^"]+)"', block(header, 'constexpr auto groups ='))
        self.assertEqual(len(extra), len(set(extra)))
        # The scheduled foliage pass already owns the parent interval.
        expected = set(extra) | {'foliage', 'foliage_count', 'foliage_prefix', 'foliage_emit'}
        scopes = {name for path in CLIENT.rglob('*.cpp')
                  for name in re.findall(r'(?:PassGl|Rhi)::ScopedDebugGroup\s+\w+\("([^"]+)"\)', read(path))}
        self.assertSetEqual(scopes, expected)
        helper = block(read(CLIENT / 'rendering/rhi/DebugGroups.h'), 'struct ScopedDebugGroup')
        self.assertIn('if (timing.owner) pass_ = timing.begin(timing.owner, label)', compact(helper))
        self.assertIn('if (timing.owner) timing.end(timing.owner, pass_)', compact(helper))
        pipeline = read(CLIENT / 'rendering/RenderPipeline.cpp')
        begin = block(pipeline, 'void RenderPipeline::begin_gpu_pass_timing_presentation(')
        self.assertTrue(compact(begin).startswith('if (!m_pass_timing) return;'))
        self.assertIn('m_gpu_timers_suppressed', begin)
        self.assertIn('m_pass_timing->begin_group(label)', begin)
        self.assertIn('m_pass_timing->end_pass(', begin)
        for method in ('end_gpu_pass_timing_presentation', 'discard_gpu_pass_timing_presentation',
                       'finish_gpu_pass_timing'):
            self.assertIn('PassGl::group_timing() = {};', block(pipeline, f'RenderPipeline::{method}('))

    def test_every_timer_has_an_unconditional_group_and_name(self):
        source = read(CLIENT / "rendering/RenderPipeline.cpp")
        enum = re.sub(r"//[^\n]*", "", block(
            read(CLIENT / "rendering/RenderPipeline.h"), "enum class GpuTimerPass"))
        passes = [re.match(r"\s*(\w+)", entry).group(1)
                  for entry in enum.split(",") if entry.strip()]
        self.assertEqual(passes.pop(), "Count")
        names = re.findall(r'"([^"\n]+)"', block(source, 'kGpuTimerPassNames[] ='))
        for index, name in enumerate(passes):
            with self.subTest(pass_name=name):
                self.assertLess(index, len(names), f"{name}: add its kGpuTimerPassNames entry")
                expected = re.sub(r"(?<!^)([A-Z])", r"_\1", name).lower()
                self.assertEqual(names[index], {'Particle': 'particles', 'GBuffer': 'gbuffer'}.get(name, expected),
                                 f"{name}: keep its capture name in enum order")
                if name in ('FoliageCount', 'FoliagePrefix', 'FoliageEmit'):
                    scatter = block(read(CLIENT / 'rendering/passes/FoliagePass.cpp'),
                                    'bool FoliagePass::dispatch_scatter()')
                    self.assertIn(f'Rhi::ScopedDebugGroup group("{names[index]}")', scatter,
                                  f"{name}: bracket the scatter sub-step independently of timers")
                    label_at = scatter.index(f'Rhi::ScopedDebugGroup group("{names[index]}")')
                    opening = scatter.rfind('{', 0, label_at)
                    self.assertEqual(scatter[opening + 1:label_at].strip(), '',
                                     f'{name}: open the group at the sub-step scope entry')
                    before = scatter[:opening].rstrip()
                    self.assertTrue(before.endswith(';') or before.endswith('}'),
                                    f'{name}: the sub-step group must not depend on flags')
                else:
                    self.assertIn(f'begin_gpu_pass_timer(GpuTimerPass::{name})', source,
                                  f"{name}: bracket execution with begin/end_gpu_pass_timer")
                    self.assertIn(f'end_gpu_pass_timer(GpuTimerPass::{name})', source)
                    for action, operation in (('begin', 'push'), ('end', 'pop')):
                        body = block(source, f'void RenderPipeline::{action}_gpu_pass_timer(')
                        body = re.sub(r'//[^\n]*|/\*.*?\*/', '', body, flags=re.S).strip()
                        first = body.split(';', 1)[0]
                        self.assertTrue(first.startswith(f'PassGl::{operation}_debug_group('),
                                        f"{name}: {action} must {operation} before any flag or return")
                        self.assertEqual(body.count(f'PassGl::{operation}_debug_group('), 1,
                                         f"{name}: {action} must have exactly one unconditional {operation}")
        self.assertEqual(len(names), len(passes), 'keep pass names and enum in lockstep')

    def test_every_executor_is_named(self):
        source = read(CLIENT / 'rendering/RenderPipeline.cpp')
        table = block(source, 'RenderPipeline::stage_executor_table() {')
        entries = re.findall(r'{\s*"([^"\n]+)"\s*,\s*&RenderPipeline::(execute_stage_\w+)\s*}', table)
        self.assertTrue(entries)
        for node, executor in entries:
            with self.subTest(stage=node):
                body = block(source, f'void RenderPipeline::{executor}(')
                timed = re.search(r'begin_gpu_pass_timer\(GpuTimerPass::(\w+)\)', body)
                direct = re.search(r'PassGl::ScopedDebugGroup \w+\("' + node + r'"\)', body)
                self.assertTrue(timed or direct,
                                f"{node}: add a GpuTimerPass bracket or ScopedDebugGroup to {executor}")
                if timed:
                    self.assertIsNone(direct, f"{node}: remove the duplicate stage group")
                    for pass_name in re.findall(r'begin_gpu_pass_timer\(GpuTimerPass::(\w+)\)', body):
                        if pass_name == 'GBuffer':
                            finish = block(source, 'void RenderPipeline::finish_gbuffer_stage()')
                            self.assertIn('end_gpu_pass_timer(GpuTimerPass::GBuffer)', finish)
                        else:
                            begin = f'begin_gpu_pass_timer(GpuTimerPass::{pass_name})'
                            end = f'end_gpu_pass_timer(GpuTimerPass::{pass_name})'
                            self.assertEqual(body.count(begin), body.count(end),
                                             f'{node}: balance every {pass_name} bracket')
                            interval = body[body.index(begin):body.index(end)]
                            self.assertNotIn('return;', interval,
                                             f'{node}: close {pass_name} before an early return')
                if direct:
                    prefix = re.sub(r'//[^\n]*|/\*.*?\*/', '', body[:direct.start()], flags=re.S)
                    self.assertEqual(prefix.replace('{', '').strip(), '',
                                     f'{node}: open the stage group before flags or early returns')
        plant = block(source, 'void RenderPipeline::execute_stage_plant_procgen(')
        # GBuffer spans two executors: the nested plant group must close first.
        self.assertIn('PassGl::ScopedDebugGroup', plant,
                      'plant_procgen: add a nested scoped group before finish_gbuffer_stage')
        group_at = plant.index('PassGl::ScopedDebugGroup')
        self.assertIn('}', plant[group_at:plant.index('finish_gbuffer_stage();')],
                      'plant_procgen: close the nested group before finishing GBuffer')

    def test_group_helpers_balance_and_labels_guard_missing_entry_points(self):
        source = read(CLIENT / 'rendering/rhi/gl/DebugGroups.cpp')
        push = block(source, 'bool push_debug_group(')
        pop = block(source, 'void pop_debug_group(')
        self.assertIn('if (glPushDebugGroup && glPopDebugGroup)', push)
        self.assertIn('++depth', push)
        self.assertIn('glPopDebugGroup && depth > 0', pop)
        self.assertIn('--depth', pop)
        scope = block(read(CLIENT / 'rendering/rhi/DebugGroups.h'), 'struct ScopedDebugGroup')
        self.assertIn('pushed_(push_debug_group(label))', scope)
        self.assertIn('if (pushed_) pop_debug_group()', compact(scope))
        self.assertIn('using Rhi::ScopedDebugGroup;', read(CLIENT / 'rendering/passes/PassGlHelpers.h'))
        self.assertIn('using Rhi::Gl::label_gl_object;', read(CLIENT / 'rendering/passes/PassGlHelpers.h'))
        self.assertIn('Gl::label_gl_object(', read(CLIENT / 'rendering/rhi/gl/SceneStorage.cpp'))
        self.assertIn('Gl::label_gl_object(', read(CLIENT / 'rendering/rhi/gl/SceneTextures.cpp'))
        label = compact(block(source, 'void label_gl_object('))
        self.assertTrue(label.startswith('if (name == 0) { return; }'))
        self.assertIn('if (glObjectLabel && is_valid_gl_object_name(identifier, name))', label)
        pool = block(read(CLIENT / 'rendering/rhi/gl/TerrainPool.cpp'), 'u32 TerrainPool::add_block(')
        self.assertIn('std::string("terrain.pool.") + label_seed + "." + std::to_string(block_index)', pool)
        for kind, field in (('GL_VERTEX_ARRAY', 'vao'), ('GL_BUFFER', 'vbo'), ('GL_BUFFER', 'ebo')):
            self.assertIn(f'Gl::label_gl_object({kind}, mapping->{field}, base + ".{field}")', pool)
        label = compact(block(source, 'void LabelGlObject('))
        self.assertTrue(label.startswith('if (name == 0) { return; }'))
        self.assertIn('if (glObjectLabel)', label)

    def test_ui_group_covers_hud_menus_and_debug_overlay(self):
        ui = block(read(CLIENT / 'ui/Rml_UIManager.cpp'), 'void RmlUiManager::Render()')
        self.assertIn('PassGl::ScopedDebugGroup group("rml_ui")', ui,
                      'rml_ui: scope RmlUiManager::Render so menus and HUD are named')
        self.assertLess(ui.index('ScopedDebugGroup'), ui.index('BeginFrame('))
        main = read(CLIENT / 'main_client.cpp')
        group = main.index('PassGl::ScopedDebugGroup ui_group("UI")')
        end = main.index('if (g_rb_active || frame_attribution_enabled)', group)
        self.assertIn('g_uiManager->Render()', main[group:end])
        self.assertIn('ImGuiBackend::render', main[group:end])

    def test_far_world_submission_is_named_where_gl_is_available(self):
        pipeline = read(CLIENT / 'rendering/RenderPipeline.cpp')
        lambda_at = pipeline.index('gbuffer_input.submit_ladder =')
        body = pipeline[lambda_at:pipeline.index('};', lambda_at)]
        self.assertIn('PassGl::ScopedDebugGroup group("far_world")', body)
        self.assertLess(body.index('ScopedDebugGroup'), body.index('m_far_world->Submit('))
        for name in ('FarWorldRenderer.cpp', 'FarWorldHandoffRenderer.cpp'):
            self.assertNotIn('PassGlHelpers.h', read(CLIENT / 'rendering' / name),
                             f'{name} builds without GL: name the group at the call site')

    def test_every_gl_allocation_has_an_object_label(self):
        # Reserved names are not GL objects until first use. These owner paths
        # label after materialization, sometimes in a different member function.
        deferred = {
            ('rendering/rhi/gl/Timestamps.cpp', 'Queries', 'ids'):
                ('label_gl_object(GL_QUERY, ids[i], "gpu.timestamp")', 'create labels every materialised query'),
            ('rendering/rhi/gl/FarUpload.cpp', 'VertexArrays', 'name'):
                ('label_gl_object(GL_VERTEX_ARRAY, static_cast<GLuint>(binding), "far_volume.tile.vao")',
                 'driver labels during initial layout setup'),
            ('rendering/rhi/gl/FarUpload.cpp', 'Buffers', 'name'):
                ('label_gl_object(GL_BUFFER, static_cast<GLuint>(binding),', 'driver labels during upload'),
        }
        used = set()
        kinds = {'Buffers': 'GL_BUFFER', 'Textures': 'GL_TEXTURE', 'Framebuffers': 'GL_FRAMEBUFFER',
                 'VertexArrays': 'GL_VERTEX_ARRAY', 'Renderbuffers': 'GL_RENDERBUFFER',
                 'Queries': 'GL_QUERY'}
        files = sorted((CLIENT / 'rendering').rglob('*')) + sorted((CLIENT / 'ui/gl3').rglob('*'))
        for path in files:
            if path.suffix not in ('.h', '.cpp', '.ipp'):
                continue
            source = read(path)
            relative = path.relative_to(CLIENT).as_posix()
            for site in re.finditer(r'gl(?:Gen|Create)(Buffers|Textures|Framebuffers|VertexArrays|'
                                    r'Renderbuffers|Queries)\(([^;]+)\);', source):
                kind, arguments = site.groups()
                destination = compact(arguments.split(',')[-1]).removeprefix('&')
                key = (relative, kind, destination)
                with self.subTest(site=key):
                    if key in deferred:
                        proof, reason = deferred[key]
                        self.assertTrue(re.sub(r'\s+', '', proof) in re.sub(r'\s+', '', source),
                                        f'{key}: restore delayed label: {reason}')
                        used.add(key)
                        continue
                    # A direct label must occur in this creation function, after allocation.
                    end = source.find('\n}\n', site.end())
                    body = source[site.end():end if end >= 0 else len(source)]
                    label = (r'(?:label_gl_object|LabelGlObject)\(\s*(?:' + kinds[kind] +
                             r'|(?:\w+::)*kLabel\w+),\s*' + re.escape(destination) + r'\s*,')
                    self.assertRegex(body, label,
                                     f'{key}: label after first bind, or document deferred ownership above')
            # AttributedGl owns bookkeeping; each program must also be named here.
            for program in re.finditer(r'\b(\w+)\s*=\s*(?:[\w:]*CreateProgram\(glCreateProgram\)|glCreateProgram\(\));', source):
                end = source.find('\n}\n', program.end())
                body = source[program.end():end if end >= 0 else len(source)]
                self.assertRegex(body, r'(?:label_gl_object|LabelGlObject)\(\s*'
                                 r'(?:GL_PROGRAM|(?:\w+::)*kLabelProgram),\s*' + program.group(1) + r'\s*,',
                                 f'{relative}: label program {program.group(1)} after creation')
        self.assertEqual(used, set(deferred), 'remove stale deferred-label exceptions')

    def test_gen_names_are_labelled_after_their_first_bind(self):
        sources = {}
        for path in sorted((CLIENT / 'rendering').rglob('*')) + sorted((CLIENT / 'ui/gl3').rglob('*')):
            if path.suffix in ('.h', '.cpp', '.ipp'):
                sources[path.relative_to(CLIENT).as_posix()] = read(path)
        self.assertEqual(unbound_gen_labels(sources), set(),
                         'glObjectLabel is skipped before the first bind: label after the bind or use glCreate*')

    def test_first_bind_pin_tells_bound_helper_and_dsa_labels_from_early_ones(self):
        early = 'void f() { glGenTextures(1, &tex); label_gl_object(GL_TEXTURE, tex, "a"); glBindTexture(GL_TEXTURE_2D, tex); }'
        bound = 'void f() { glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex); label_gl_object(GL_TEXTURE, tex, "a"); }'
        branch = ('void f() { glGenBuffers(1, &b); if (x) { glBindBuffer(GL_ARRAY_BUFFER, b); }'
                  ' label_gl_object(GL_BUFFER, b, "a"); }')
        direct = 'void f() { glCreateTextures(GL_TEXTURE_2D, 1, &tex); label_gl_object(GL_TEXTURE, tex, "a"); }'
        helper = ('static void fill(unsigned id) { glBindBuffer(GL_ARRAY_BUFFER, id); }\n'
                  'void f() { glGenBuffers(1, &b); fill(b); label_gl_object(GL_BUFFER, b, "a"); }')
        owner = ('void Owner::attach(Item& item) { glBindFramebuffer(GL_FRAMEBUFFER, item.id); }\n'
                 'void f() { glGenFramebuffers(1, &item.id); attach(item); label_gl_object(GL_FRAMEBUFFER, item.id, "a"); }')
        commented = ('void f() { glGenTextures(1, &tex); label_gl_object(GL_TEXTURE, tex, "a");'
                     ' // glBindTexture(GL_TEXTURE_2D, tex);\n}')
        for name, text, expected in (('early', early, {('x', 'Textures', 'tex')}),
                                     ('bound', bound, set()),
                                     ('conditional bind', branch, {('x', 'Buffers', 'b')}),
                                     ('glCreate', direct, set()),
                                     ('helper', helper, set()),
                                     ('owner helper', owner, set()),
                                     ('commented bind', commented, {('x', 'Textures', 'tex')})):
            with self.subTest(case=name):
                self.assertEqual(unbound_gen_labels({'x': text}), expected)

    def test_sky_lut_objects_are_labelled_after_their_first_bind(self):
        # glObjectLabel is skipped for a generated name that was never bound, so a
        # label placed between glGen and glBind leaves the object unnamed in captures.
        backend = CLIENT / 'rendering/rhi/gl'
        source = read(backend / 'Atmosphere.cpp')
        self.assertEqual(source.count('glGenBuffers('), 1)
        self.assertNotIn('glGenTextures(', source)
        deferred = block(source, 'bool allocate()')
        self.assertLess(deferred.index('glGenBuffers(1, &buffer)'),
                        deferred.index('glBindBuffer(GL_COPY_WRITE_BUFFER, buffer)'))
        self.assertLess(deferred.index('glBindBuffer(GL_COPY_WRITE_BUFFER, buffer)'),
                        deferred.index('label_gl_object(GL_BUFFER, buffer, "sky.lut.deferred_readback")'))
        self.assertIn('m_output.allocate(kSkyViewBytes, "sky.lut.compute_ssbo")', source)
        storage = block(read(backend / 'Compute.cpp'), 'bool StorageBuffer::allocate(')
        self.assertLess(storage.index('glBindBuffer(GL_SHADER_STORAGE_BUFFER, name)'),
                        storage.index('label_gl_object(GL_BUFFER, name, label)'))
        for label in ('transmittance', 'multiscatter', 'skyview'):
            self.assertIn(f'"sky.lut.{label}"', source)
        self.assertEqual(block(source, 'bool Atmosphere::ensure_textures(').count('allocate_texture('), 3)
        self.assertIn('.debug_label = shape.label', block(source, 'TextureHandle allocate_texture('))
        registry = read(backend / 'ResourceStorage.cpp')
        create = compact(block(registry, 'RenderResourceRegistry::create_texture('))
        self.assertIn('glBindTexture(target, gl_id)', block(registry, 'bool allocate_texture_storage('))
        self.assertLess(create.index('allocate_texture_storage(owned.gl_id, owned.desc)'),
                        create.index('label_gl_object(GL_TEXTURE, owned.gl_id, label)'))
        self.assertIn('label = desc.debug_label ? std::string(desc.debug_label) :', create)

    def test_shader_program_names_survive_cache_hits_and_reload(self):
        shader = read(CLIENT / 'rendering/Shader.cpp')
        build = block(shader, 'Shader::buildProgram(')
        self.assertIn('Filesystem::GenericPathString(std::filesystem::path(fragmentPath).stem())', build)
        self.assertIn('Rhi::Program::graphics(', build)
        build = block(read(CLIENT / 'rendering/rhi/gl/Program.cpp'), 'Program Program::graphics(')
        self.assertIn('label_gl_object(GL_PROGRAM, cached_program, label)', build)
        self.assertIn('label_gl_object(GL_PROGRAM, program, label)', build)
        reload = block(shader, 'bool Shader::Reload(')
        self.assertIn('buildProgram(m_vertex_path.c_str(), m_fragment_path.c_str())', reload)
        for path in sorted((CLIENT / 'rendering').rglob('*.cpp')):
            for label in re.findall(r'label_gl_object\(\s*GL_PROGRAM,[^;]+;', read(path)):
                self.assertNotIn('->Id()', label,
                                 f'{path.name}: use the central Shader name so reload preserves it')

    def test_capture_recipe_links_and_flags_match_the_shipping_parsers(self):
        recipe = read(ROOT / 'docs/gpu-capture-recipe.md')
        parsers = read(CLIENT / 'main_client.cpp') + read(CLIENT / 'core/RuntimeScenarioConfig.cpp')
        for flag in sorted(set(re.findall(r'--[a-z][a-z-]+', recipe))):
            self.assertIn('"' + flag + '"', parsers, f'{flag}: document a shipping CLI option')
        for name in ('render-benchmark.md', 'performance.md', 'index.md'):
            self.assertIn('(gpu-capture-recipe.md)', read(ROOT / 'docs' / name))
        for claim in ('2026-12-14', 'GPU Trace', 'KHR_debug', 'separate runs',
                      'not_instrumented', 'gpu-pass-timing-summary.csv',
                      'pass-attribution-summary.csv', 'attribution_frame'):
            # Coverage limitations are detailed in the linked benchmark document.
            reference = recipe + read(ROOT / 'docs/render-benchmark.md')
            self.assertIn(claim, reference)

    def test_csv_failure_latches_but_drains_to_empty(self):
        pipeline = read(CLIENT / 'rendering/RenderPipeline.cpp')
        header = read(CLIENT / 'rendering/RenderPipeline.h')
        self.assertIn('bool m_pass_timing_csv_failed = false;', header)
        drain = block(pipeline, 'while (m_pass_timing->pop(frame))')
        failed = block(drain, 'if (!m_pass_timing_csv_failed && !m_pass_timing_recorder->record(frame))')
        self.assertIn('m_pass_timing_csv_failed = true;', failed)
        self.assertIn('"GPU pass timing CSV write failed"', failed)
        self.assertNotIn('break;', drain)
        self.assertNotIn('return', drain)

class GpuStageAttributionWiring(unittest.TestCase):
    stages = (
        ('DepthBlitToLighting', 'depth_blit_to_lighting'),
        ('OpaqueSnapshot', 'opaque_snapshot'),
        ('FroxelInject', 'froxel_inject'),
        ('FroxelIntegrate', 'froxel_integrate'),
        ('TaauResolve', 'taau_resolve'),
        ('FoliageCount', 'foliage_count'),
        ('FoliagePrefix', 'foliage_prefix'),
        ('FoliageEmit', 'foliage_emit'),
        ('CloudDome', 'cloud_dome'),
        ('CloudComposite', 'cloud_composite'),
    )

    def setUp(self):
        self.pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        self.measurement = read(CLIENT / "app/RenderMeasurement.h")
        self.main = read(CLIENT / "main_client.cpp")

    def test_software_renderer_refused_before_pipeline_startup(self):
        log = "GL_VENDOR='{}' GL_RENDERER='{}' GL_VERSION='{}'"
        self.assertEqual(self.main.count(log), 1)
        host = read(CLIENT / "rendering/rhi/gl/WindowHost.cpp")
        self.assertIn("gladLoadGLLoader(", block(host, "bool WindowHost::load_graphics("))
        steps = ["window_host.load_graphics()", "DetectHardwareInfo(window)", log,
                 "if (gl_renderer.software)", "renderPipeline.startup("]
        positions = [self.main.index(step) for step in steps]
        self.assertEqual(positions, sorted(positions))
        guard = block(self.main, "if (gl_renderer.software)")
        self.assertIn("scenario_config.software_renderer_refusal(", guard)
        self.assertIn("SoftwareGlRendererRefused", guard)
        self.assertIn("Mesa D3D12 translation layer", guard)
        self.assertIn("return 2;", guard)
        self.assertIn('j["gl_renderer"] = gl_renderer.report()', self.main)
        self.assertIn('runtime_boot_recorder.set_gl_renderer(gl_renderer.report())', self.main)

    def assert_bracket(self, body, stage, operation):
        begin = body.index(f"begin_gpu_pass_timer(GpuTimerPass::{stage})")
        end = body.index(f"end_gpu_pass_timer(GpuTimerPass::{stage})")
        self.assertLess(begin, body.index(operation))
        self.assertLess(body.index(operation), end)
        self.assertNotIn("return", body[begin:end])

    def test_render_operations_keep_timestamp_brackets_on_all_paths(self):
        operations = ('graphics().copy_depth(', 'copy_lighting_color_to_opaque_texture(',
                      'execute_inject(', 'execute_integrate(', 'm_taau_pass->execute(')
        for (stage, name), operation in zip(self.stages, operations):
            with self.subTest(stage=name):
                body = block(self.pipeline, f"void RenderPipeline::execute_stage_{name}(")
                self.assert_bracket(body, stage, operation)
        skybox = block(self.pipeline, "void RenderPipeline::execute_stage_skybox(")
        self.assert_bracket(skybox, "Skybox", "m_skybox_pass->execute(")
        reduced = block(skybox, "if (m_cloud_quality > 0")
        legacy = block(skybox, "else")
        self.assert_bracket(reduced, "CloudDome", "m_skybox_pass->execute_dome(")
        self.assert_bracket(legacy, "CloudDome", "m_skybox_pass->execute(")
        self.assert_bracket(reduced, "CloudComposite", "SkyboxPass::composite(")
        self.assertNotIn("GpuTimerPass::CloudComposite", legacy)
        self.assertLess(reduced.index("end_gpu_pass_timer(GpuTimerPass::CloudDome)"),
                        reduced.index("begin_gpu_pass_timer(GpuTimerPass::CloudComposite)"))
        opaque = block(self.pipeline, "void RenderPipeline::execute_stage_opaque_snapshot(")
        self.assert_bracket(block(opaque, "if (!snapshot_pruned)"),
                            "OpaqueSnapshot", "copy_lighting_color_to_opaque_texture(")
        taau = block(self.pipeline, "void RenderPipeline::execute_stage_taau_resolve(")
        self.assert_bracket(block(taau, "if (m_taau_enabled)"),
                            "TaauResolve", "m_taau_pass->execute(")

    def test_scatter_dispatches_and_barriers_are_inside_separate_intervals(self):
        scatter = block(read(CLIENT / "rendering/passes/FoliagePass.cpp"),
                        "bool FoliagePass::dispatch_scatter()")
        spans = []
        for stage in range(3):
            begin = scatter.index(f"m_scatter_gpu_timers[{stage}].begin()")
            end = scatter.index(f"m_scatter_gpu_timers[{stage}].end()")
            commands = scatter[begin:end]
            self.assertEqual(commands.count("encoder.dispatch("), 1)
            self.assertIn(("scatter_constants", "prefix", "NextUse::Indirect")[stage], commands)
            backend = block(read(CLIENT / "rendering/rhi/gl/Compute.cpp"), "bool Gl::dispatch(")
            self.assertLess(backend.index("AttributedGl::Submit(glDispatchCompute"),
                            backend.index("glMemoryBarrier(resolved.barriers)"))
            self.assertNotIn("return", commands)
            spans.append((begin, end))
        self.assertLess(spans[0][1], spans[1][0])
        self.assertLess(spans[1][1], spans[2][0])
        refresh = block(self.pipeline, "void RenderPipeline::refresh_scatter_gpu_timers()")
        names = re.findall(r"gpu_pass_timer\(GpuTimerPass::(\w+)\)", refresh)
        self.assertEqual(names, ['FoliageCount', 'FoliagePrefix', 'FoliageEmit'])
        finish = block(self.pipeline, "void RenderPipeline::finish_gpu_pass_timer_frame()")
        self.assertLess(finish.index("++m_gpu_timers.frame_index"),
                        finish.index("refresh_scatter_gpu_timers()"))

    def test_names_append_and_both_report_sums_cover_only_disjoint_intervals(self):
        legacy = ['shadow', 'gbuffer', 'ssao', 'ssao_blur', 'lighting', 'water',
                  'skybox', 'particle', 'foliage', 'aerial', 'final_blit']
        expected = legacy + [name for _, name in self.stages]
        names = re.findall(r'"([^"\n]+)"', block(self.measurement, 'kPassNames ='))
        self.assertEqual(names, expected)
        debug_names = re.findall(r'"([^"\n]+)"', block(self.pipeline, 'kGpuTimerPassNames[] ='))
        self.assertEqual([name.replace('particles', 'particle') for name in debug_names], expected)
        header = read(CLIENT / "rendering/RenderPipeline.h")
        enum = block(header, "enum class GpuTimerPass")
        self.assertEqual(re.findall(r"\b(\w+),", enum)[-11:-1], [stage for stage, _ in self.stages])
        collect = compact(block(self.pipeline, "void RenderPipeline::collect_gpu_pass_timers()"))
        for stage, name in self.stages:
            self.assertIn(f"m_last_render_pass_stats.{name}_gpu_ms = "
                          f"m_gpu_timers.last_gpu_ms[static_cast<size_t>(GpuTimerPass::{stage})]", collect)
        times = re.search(r"const std::array stage_times\s*=\s*\{(.*?)\};", self.main, re.S).group(1)
        self.assertEqual(re.findall(r"s\.(\w+)_gpu_ms", times), [name for _, name in self.stages])
        legacy_count = int(re.search(r"kLegacyPassCount = (\d+)", self.measurement).group(1))
        summed_count = int(re.search(r"kSummedPassCount = (\d+)", self.measurement).group(1))
        main_condition = re.search(r"if \((Measurement::kLegacyPassCount.*?)\)", self.main).group(1)
        query_condition = re.search(r"if \((pass < kSummedPassCount.*?)\)", self.measurement).group(1)
        for index, (_, name) in enumerate(self.stages):
            contributes = name not in ('cloud_dome', 'cloud_composite')
            self.assertEqual(cpp_expression(main_condition, **{
                'Measurement::kLegacyPassCount': legacy_count, 'stage': index,
                'Measurement::kSummedPassCount': summed_count}), contributes)
            self.assertEqual(cpp_expression(query_condition, **{
                'pass': legacy_count + index, 'kSummedPassCount': summed_count,
                'pass_sample': True}), contributes)
        self.assertIn('gpu_stage_totals[stage] += stage_times[stage]', self.main)
        self.assertIn('rb_total += stage_times[stage]', self.main)
        self.assertIn('gpu_stage_totals[stage] / n', self.main)
        self.assertIn('Measurement::kPassNames[Measurement::kLegacyPassCount + stage]', self.main)
        report = read(CLIENT / 'app/RenderBenchmarkReport.h')
        self.assertIn('row["passes"][kPassNames[pass]]', report)
        self.assertIn('row["gpu_timer_unavailable"]["frame"] = sample.gpu_unavailable;', report)
        self.assertIn('row["gpu_timer_unavailable"][kPassNames[pass]]', report)
        self.assertIn('sample.pass_unavailable[pass]', report)
        self.assertIn('report["avg_ms"][kPassNames[pass]]', report)

    def test_appended_gpu_stages_preserve_legacy_and_exclude_cloud_substages(self):
        import runpy

        helpers = runpy.run_path(str(ROOT / 'tools/perf/test_render_contract.py'))
        contract = helpers['contract']
        artifact = helpers['artifact']
        qualified = helpers['QUALIFIED']
        perf = helpers['perf']
        import copy

        self.assertEqual(contract.validate(artifact(), qualified)['verdict'], 'PASS')
        data = artifact()
        stages = ('depth_blit_to_lighting', 'opaque_snapshot', 'froxel_inject',
                  'froxel_integrate', 'taau_resolve', 'foliage_count', 'foliage_prefix',
                  'foliage_emit', 'cloud_dome', 'cloud_composite')
        for row in data['frame_samples']:
            for name in stages:
                row['passes'][name] = {'issued': True, 'ms': 0.01}
            row['gpu_pass_sum_ms'] += 0.08
        for name in stages:
            data['avg_ms'][name] = 0.01
        values = [row['gpu_pass_sum_ms'] for row in data['frame_samples']]
        summary = perf.summarize(values, 'ms')
        data['distribution']['gpu_pass_sum_ms'].update({key: summary[key] for key in contract.STATS})
        data['avg']['gpu_pass_sum_ms'] = sum(values) / len(values)
        data['avg_ms']['total'] = data['avg']['gpu_pass_sum_ms']
        self.assertEqual(contract.validate(data, qualified)['verdict'], 'PASS')
        for name in stages:
            for changed in ('missing', 'unavailable', 'unissued', 'negative', 'mean'):
                broken = copy.deepcopy(data)
                timer = broken['frame_samples'][0]['passes'][name]
                if changed == 'missing':
                    del broken['frame_samples'][0]['passes'][name]
                elif changed == 'unavailable':
                    timer['ms'] = None
                elif changed == 'unissued':
                    timer['issued'] = False
                elif changed == 'negative':
                    timer['ms'] = -1
                else:
                    broken['avg_ms'][name] = 1
                with self.subTest(stage=name, changed=changed), self.assertRaises(ValueError):
                    contract.validate(broken, qualified)
        for name in stages:
            broken = copy.deepcopy(data)
            # Every added disjoint interval affects the sum; cloud diagnostics do not.
            broken['frame_samples'][0]['passes'][name]['ms'] += 0.1
            broken['avg_ms'][name] += 0.1 / len(broken['frame_samples'])
            with self.subTest(stage=name):
                if name in ('cloud_dome', 'cloud_composite'):
                    self.assertEqual(contract.validate(broken, qualified)['verdict'], 'PASS')
                else:
                    with self.assertRaisesRegex(ValueError, 'pass sum'):
                        contract.validate(broken, qualified)
        for mutation in ('unknown', 'mixed'):
            broken = copy.deepcopy(data)
            if mutation == 'unknown':
                broken['frame_samples'][0]['passes']['unknown'] = {'issued': False, 'ms': None}
            else:
                for name in stages:
                    del broken['frame_samples'][1]['passes'][name]
            with self.subTest(mutation=mutation), self.assertRaisesRegex(ValueError, 'pass timer coverage'):
                contract.validate(broken, qualified)

    def test_new_queries_are_opt_in_and_keep_the_nonblocking_ring(self):
        enable = block(self.pipeline, "void RenderPipeline::set_gpu_stage_attribution(")
        guard = re.search(r"if \((.*?)\)", enable).group(1)
        for enabled in (False, True):
            for supported in (False, True):
                for created in (False, True):
                    self.assertEqual(cpp_expression(guard, **{
                        'enabled': enabled, 'm_gpu_timers.supported': supported,
                        'm_gpu_stage_queries_created': created}), enabled and supported and not created)
        for endpoint in ('begin', 'end'):
            self.assertIn(f'Rhi::Timestamps::create(slot.{endpoint}_queries.data() + first, count)',
                          block(enable, 'if (enabled'))
            finish = block(self.pipeline, 'void RenderPipeline::finish_gpu_pass_timer_frame()')
            self.assertIn(f'Rhi::Timestamps::label(slot.{endpoint}_queries[pass], base + ".{endpoint}")',
                          finish)
        self.assertIn('frame_attribution_enabled || !g_app.capture.render_benchmark_path.empty()', compact(self.main))
        handle = block(self.pipeline, 'GpuPassTimer RenderPipeline::gpu_pass_timer(')
        self.assertIn('m_gpu_timers_suppressed', handle)
        self.assertIn('!m_gpu_stage_attribution', handle)
        self.assertIn('return {};', handle)
        foliage = read(CLIENT / 'rendering/passes/FoliagePass.cpp')
        timer = (block(foliage, 'void GpuPassTimer::begin()') +
                 block(foliage, 'void GpuPassTimer::end()'))
        self.assertIn('Rhi::Timestamps::stamp(begin_query)', block(timer, 'if (begin_query)'))
        self.assertIn('Rhi::Timestamps::stamp(end_query)', block(timer, 'if (end_query)'))
        self.assertIn('benchmark->begin_pass(pass)', timer)
        self.assertIn('benchmark->end_pass(pass)', timer)
        collect = block(self.pipeline, 'void RenderPipeline::collect_gpu_pass_timers()')
        self.assertIn('(m_gpu_timers.frame_index + 1u) % kGpuTimerFrameRing', collect)
        for endpoint in ('begin', 'end'):
            self.assertLess(collect.index(f'!Rhi::Timestamps::available(read_slot.{endpoint}_queries[pass])'),
                            collect.index('Rhi::Timestamps::result('))
        self.assertIn('continue;', block(collect, 'if (!Rhi::Timestamps::available('))
        backend = read(CLIENT / 'rendering/rhi/gl/Timestamps.cpp')
        poll = block(backend, 'bool Timestamps::available(')
        self.assertLess(poll.index('GL_QUERY_RESULT_AVAILABLE'), poll.index('if (ready != GL_TRUE)'))
        self.assertLess(poll.index('if (ready != GL_TRUE)'), poll.index('glGetQueryObjectui64v'))
        self.assertIn('GL_QUERY_RESULT_NO_WAIT', poll)
        self.assertNotRegex(backend, r'\bGL_QUERY_RESULT\b')
        for source in (enable, handle, timer, collect, backend):
            self.assertNotIn('glFinish', source)
            self.assertNotIn('glClientWaitSync', source)


    def test_gpu_timer_poll_only_checks_last_timestamp_before_result(self):
        collect = block(self.pipeline, 'void RenderPipeline::collect_gpu_pass_timers()')
        self.assertIn('PerfLever::GpuTimerPoll', collect)
        fallback = block(collect, 'if (!single_poll)')
        self.assertIn('!Rhi::Timestamps::available(read_slot.begin_queries[pass])', fallback)
        self.assertIn('!Rhi::Timestamps::available(read_slot.end_queries[pass])', fallback)
        fast = collect.replace(fallback, '')
        self.assertNotIn('Rhi::Timestamps::available(', fast)
        self.assertIn('Rhi::Timestamps::pair_available(read_slot.begin_queries[pass], '
                      'read_slot.end_queries[pass])', compact(fast))
        self.assertLess(fast.index('pair_available('), fast.index('Rhi::Timestamps::result('))
        self.assertIn('continue;', block(fast, 'else if (!Rhi::Timestamps::pair_available('))
        self.assertIn('static bool pair_available(Query earlier, Query later)',
                      read(CLIENT / 'rendering/rhi/Timestamps.h'))
        backend = read(CLIENT / 'rendering/rhi/gl/Timestamps.cpp')
        pair = block(backend, 'bool Timestamps::pair_available(')
        # Only the later stamp is polled; the earlier one is read without waiting.
        self.assertNotIn('GL_QUERY_RESULT_AVAILABLE', pair)
        self.assertLess(pair.index('if (!available(later))'), pair.index('glGetQueryObjectui64v'))
        self.assertIn('glGetQueryObjectui64v(slot->object, GL_QUERY_RESULT_NO_WAIT, &value)', pair)
        swap = self.main.split('g_rb_before_swap = std::chrono::steady_clock::now();', 1)[1].split(
            'const auto benchmark_present_end', 1)[0]
        self.assertIn("window_host.present()", swap)
        self.assertNotRegex(swap, r'gl(Finish|Flush|ReadPixels|GetQuery|ClientWait)')

    def test_gpu_pass_timers_reject_non_advancing_timestamps(self):
        init = block(self.pipeline, 'void RenderPipeline::init_gpu_pass_timers()')
        self.assertIn('!Rhi::Timestamps::supported()', init)
        backend = read(CLIENT / 'rendering/rhi/gl/Timestamps.cpp')
        supported = block(backend, 'bool Timestamps::supported()')
        for required in ('glQueryCounter', 'glGetQueryObjectui64v', 'glGetQueryObjectiv',
                         'glGenQueries', 'glDeleteQueries', 'counter_bits()'):
            self.assertIn('!' + required, supported)
        counter_bits = block(backend, 'unsigned Timestamps::counter_bits()')
        self.assertIn('glGetQueryiv(GL_TIMESTAMP, GL_QUERY_COUNTER_BITS, &bits)', counter_bits)
        self.assertIn('bits > 0 && bits <= 64', counter_bits)
        self.assertIn('m_gpu_timers.counter_bits = Rhi::Timestamps::counter_bits();', init)
        collect = block(self.pipeline, 'void RenderPipeline::collect_gpu_pass_timers()')
        self.assertIn('gpu_timestamp_pair_ms(', collect)
        self.assertIn('begin_ns, end_ns, m_gpu_timers.counter_bits', collect)
        self.assertNotIn('end_ns >= begin_ns', collect)
        invalid = block(collect, 'if (!duration)')
        self.assertIn('m_gpu_timers.last_gpu_ms[pass] = 0.0;', invalid)
        self.assertIn('++m_gpu_timers.non_advancing_pairs;', invalid)
        self.assertIn('m_gpu_timers.non_advancing_pairs == 0', invalid)
        self.assertIn('treated as unavailable.', invalid)
        self.assertIn('continue;', invalid)
        self.assertNotIn('resolved_sample_this_frame = true', invalid)
        self.assertLess(collect.index('read_slot.issued[pass] = false;'),
                        collect.index('if (!duration)'))
        header = read(CLIENT / 'app/GpuPassTiming.h')
        measurement = read(CLIENT / 'app/RenderMeasurement.h')
        self.assertIn('begin, end, counter_bits_, frame_advances', compact(block(header, 'void poll()')))
        self.assertIn('gpu_timestamp_backend_pair_ms<Backend>(begin, end, counter_bits_)', header)
        self.assertIn('counter_bits_ = gpu_timestamp_backend_counter_bits(backend_);',
                      block(header, 'void initialize(bool enabled,'))
        # The pair helpers are shared: they live once, in RenderMeasurement.h.
        self.assertNotIn('inline std::optional<double> gpu_timestamp_pair_ms(', header)
        helper = block(measurement, 'inline std::optional<double> gpu_timestamp_pair_ms(')
        self.assertIn('end <= begin', helper)
        wrapped = block(measurement, 'unsigned counter_bits) {')
        self.assertIn('(end - begin) & mask', wrapped)

    def test_benchmark_query_ring_uses_the_shared_width_aware_pair(self):
        measurement = read(CLIENT / 'app/RenderMeasurement.h')
        resolve = block(measurement, 'void resolve(Slot& slot, bool final_poll)')
        self.assertIn('gpu_timestamp_backend_pair_ms<Backend>(frame_begin, frame_end, counter_bits_)', resolve)
        self.assertIn('slot.equal_pair[pass] && !sample.gpu', resolve)
        accumulate = block(measurement, 'void accumulate_passes(Slot& slot)')
        self.assertIn('gpu_timestamp_backend_pass_ms<Backend>(begin, end, counter_bits_, true)', compact(accumulate))
        self.assertIn('equal_pair_without_advancing_frame', measurement)
        initialize = block(block(measurement, 'class GpuQueryRing'), 'void initialize()')
        self.assertIn('counter_bits_ = gpu_timestamp_backend_counter_bits(backend_);', initialize)
        self.assertLess(initialize.index('backend_.supported()'),
                        initialize.index('gpu_timestamp_backend_counter_bits'))
        backend = block(read(CLIENT / 'rendering/rhi/Timestamps.h'), 'struct Timestamps')
        self.assertIn('static unsigned counter_bits()', backend)
        self.assertIn('static void flush()', backend)
        backend_impl = read(CLIENT / 'rendering/rhi/gl/Timestamps.cpp')
        flush_impl = block(backend_impl, 'void Timestamps::flush()')
        self.assertIn('glFlush()', flush_impl)
        checkpoint = block(block(measurement, 'class GpuQueryRing'), 'void checkpoint_passes()')
        self.assertIn('kGpuBackendSupportsFlush<Backend>', checkpoint)
        self.assertIn('ensure_checkpoint_banks()', checkpoint)
        self.assertIn('wait_until_ready(', resolve)

    def test_no_raw_timestamp_subtraction_outside_the_pair_helpers(self):
        raw = re.compile(r'\b(?:end|end_ns|end_ts|stop|stop_ns)\s*-\s*(?:begin|begin_ns|begin_ts|start|start_ns)\b')
        helper_markers = ('inline std::optional<double> gpu_timestamp_pair_ms(',
                          'unsigned counter_bits) {')
        checked = 0
        for path in sorted(CLIENT.rglob('*')):
            if path.suffix not in ('.h', '.cpp'):
                continue
            text = read(path)
            if not re.search(r'GL_QUERY_RESULT\b|\bbackend_\.result\(|\bgpu_timestamp_pair_ms\(', text):
                continue
            checked += 1
            masked = list(mask_cpp(text))
            for marker in helper_markers:
                if marker in text:
                    body = block(text, marker)
                    start = text.index(body, text.index(marker))
                    masked[start:start + len(body)] = ' ' * len(body)
            self.assertIsNone(raw.search(''.join(masked)),
                              f'{path.name} subtracts raw GPU timestamps; use gpu_timestamp_pair_ms')
        self.assertGreaterEqual(checked, 3)

    def test_continuous_gpu_pass_timing_is_opt_in_and_nonblocking(self):
        self.assertIn('gpu_pass_timing_enabled = HasCommandLineFlag(argc, argv, "--gpu-pass-timing")',
                      compact(self.main))
        timing = block(self.main, 'if (gpu_pass_timing_enabled)')
        self.assertIn('"gl_renderer", gl_renderer.report()', timing)
        self.assertIn('set_gpu_pass_timing(true, report.dump())', timing)
        self.assertLess(self.main.index('set_gpu_pass_timing(true,'),
                        self.main.index('window_host.present()'))
        drain = block(self.pipeline, 'void RenderPipeline::drain_gpu_pass_timing()')
        self.assertIn('while (m_pass_timing->pop(frame))', drain)
        self.assertIn('m_pass_timing_recorder->record(frame)', drain)
        self.assertIn('renderPipeline.finish_gpu_pass_timing()', self.main)
        self.assertNotIn('set_gpu_pass_timing_frame', self.main + self.pipeline)
        for action in ('begin', 'end'):
            body = compact(block(self.pipeline, f'void RenderPipeline::{action}_gpu_pass_timer('))
            self.assertIn('if (!stage_timers && !m_pass_timing)', body)
            guarded = (f'if (m_pass_timing && !m_gpu_timers_suppressed) '
                       f'm_pass_timing->{action}_pass(index);')
            self.assertIn(guarded, body)
            # All pointer uses are either a null test or this guarded dereference.
            remaining = body.replace(guarded, '').replace('!m_pass_timing', '')
            self.assertNotIn('m_pass_timing', remaining)
            self.assertNotIn('if (stage_timers && !m_far_world_paired)', body)
            self.assertIn('if (!stage_timers || !m_gpu_timers.supported || m_gpu_timers_suppressed)', body)
        prepare = block(self.pipeline, 'void RenderPipeline::prepare_frame(')
        early_return = block(prepare, 'if (!draw_upload_frame(')
        self.assertIn('return;', early_return)
        self.assertNotIn('m_pass_timing->begin_frame(', self.pipeline)
        self.assertNotIn('m_pass_timing->end_frame(', self.pipeline)
        self.assertNotIn('m_pass_timing', prepare)
        finish = block(self.pipeline, 'void RenderPipeline::finish_gpu_pass_timer_frame()')
        self.assertNotIn('m_pass_timing', finish)
        header = read(CLIENT / 'app/GpuPassTiming.h')
        for forbidden in ('glFinish', 'glClientWaitSync', 'GL_QUERY_RESULT_NO_WAIT', '#include <glad'):
            self.assertNotIn(forbidden, header)
        poll = block(header, 'void poll()')
        reads = list(re.finditer(r'backend_\.result\((\w+)\)', poll))
        self.assertEqual(len(reads), 4)
        for result in reads:
            checked = poll.index(f'backend_.available({result.group(1)})')
            self.assertLess(checked, result.start())
            if result.group(1) in ('begin_query', 'end_query'):
                self.assertIn('continue;', poll[checked:result.start()])

    def test_cached_presentations_end_at_every_swap(self):
        capture = read(CLIENT / 'core/ScenarioRunnerCapture.cpp')
        for source, count in ((self.main, 2), (capture, 1)):
            self.assertNotIn('glfwSwapBuffers(', source)
            swaps = list(re.finditer(r'window_host\.present\(\)', source))
            self.assertEqual(len(swaps), count)
            for swap in swaps:
                boundary = source.rfind('renderPipeline.end_gpu_pass_timing_presentation();',
                                        0, swap.start())
                self.assertGreaterEqual(boundary, 0)
                gap = source[boundary:swap.start()]
                self.assertNotIn('renderPipeline.render_frame(', gap)
                self.assertNotIn('window_host.present()', gap)
        host = read(CLIENT / 'rendering/rhi/gl/WindowHost.cpp')
        self.assertEqual(host.count('glfwSwapBuffers('), 1)
        self.assertIn('glfwSwapBuffers(m_window);', block(host, 'void WindowHost::swap_buffers('))
        present = block(host, 'bool WindowHost::present(')
        self.assertIn('LUMIN_PROFILE_WAIT("Client present wait", swap_buffers());', present)
        self.assertNotRegex(present, r'gl(Finish|Flush|ReadPixels|GetQuery|ClientWait)')
        ui = self.main.index('ImGuiBackend::render(')
        screenshot = self.main.index('Rhi::read_backbuffer_rgb8(window_host, width, height, pixels)', ui)
        timelapse = self.main.index('!CaptureTimelapseFrame(', screenshot)
        self.assertLess(timelapse, self.main.rindex('window_host.present()'))
        # CSV draining belongs to CPU work, outside the measured present wait.
        self.assertLess(self.main.rindex('renderPipeline.end_gpu_pass_timing_presentation();'),
                        self.main.index('const auto _beforeSwap ='))
        end = block(self.pipeline, 'void RenderPipeline::end_gpu_pass_timing_presentation()')
        self.assertLess(end.index('m_pass_timing->end_presentation(attribution_frame)'),
                        end.index('drain_gpu_pass_timing()'))

    def test_multiple_renders_share_the_presentation_boundary(self):
        capture = block(read(CLIENT / 'core/ScenarioRunnerCapture.cpp'),
                        'void ScenarioRunnerImpl::onPreRenderWorldSweep(')
        begin = capture.index('renderPipeline.begin_gpu_pass_timing_presentation()')
        render = capture.index('renderPipeline.render_frame(')
        retry = capture.index('settle_uploads(')
        end = capture.index('renderPipeline.end_gpu_pass_timing_presentation()')
        self.assertLess(begin, render)
        self.assertLess(render, retry)
        self.assertLess(retry, end)
        self.assertEqual(capture.count('begin_gpu_pass_timing_presentation()'), 1)
        self.assertNotIn('m_pass_timing->begin_frame(', self.pipeline)
        self.assertNotIn('m_pass_timing->end_frame(', self.pipeline)

    def test_upload_early_return_is_inside_main_presentation(self):
        loop = block(self.main, 'while (!glfwWindowShouldClose(window))')
        begin = loop.index('renderPipeline.begin_gpu_pass_timing_presentation()')
        self.assertLess(begin, loop.index('renderPipeline.render_frame('))
        self.assertLess(begin, loop.index('onGameStateInGame(deltaTime)'))
        prepare = block(self.pipeline, 'void RenderPipeline::prepare_frame(')
        self.assertIn('return;', block(prepare, 'if (!draw_upload_frame('))
        self.assertNotIn('m_pass_timing', prepare)

    def test_failed_capture_discards_each_abandoned_presentation(self):
        capture = block(read(CLIENT / 'core/ScenarioRunnerCapture.cpp'),
                        'deps.render_and_read =')
        begin = capture.index('renderPipeline.begin_gpu_pass_timing_presentation();')
        end = capture.index('renderPipeline.end_gpu_pass_timing_presentation();')
        open_presentation = capture[begin:end]
        failures = list(re.finditer(r'\breturn false;', open_presentation))
        discard = 'renderPipeline.discard_gpu_pass_timing_presentation();'
        self.assertEqual(len(failures), 3)
        self.assertEqual(capture.count(discard), 3)
        for failure in failures:
            branch = open_presentation[open_presentation.rfind('{', 0, failure.start()):
                                       failure.start()]
            self.assertEqual(branch.count(discard), 1)
            if 'renderPipeline.end_diagnostic_capture();' in branch:
                self.assertLess(branch.index(discard),
                                branch.index('renderPipeline.end_diagnostic_capture();'))

    def test_discard_presentation_wrapper_only_forwards_when_enabled(self):
        wrapper = block(self.pipeline,
                        'void RenderPipeline::discard_gpu_pass_timing_presentation()')
        self.assertEqual(compact(wrapper),
                         'if (m_pass_timing) { PassGl::group_timing() = {}; m_pass_timing->discard_presentation(); }')
        self.assertNotIn('drain_gpu_pass_timing', wrapper)
        self.assertNotIn('end_presentation', wrapper)
        self.assertIn('void discard_gpu_pass_timing_presentation();',
                      read(CLIENT / 'rendering/RenderPipeline.h'))

    def test_mixed_presentations_use_one_counter_and_flush_on_exit(self):
        header = read(CLIENT / 'app/GpuPassTiming.h')
        begin = block(header, 'void begin_presentation()')
        end = block(header, 'void end_presentation(')
        self.assertIn('presentation_open_', begin)
        self.assertNotIn('++presentation_count_', begin)
        self.assertIn('begin_presentation()', end)
        self.assertEqual(end.count('++presentation_count_'), 1)
        finish = block(self.pipeline, 'bool RenderPipeline::finish_gpu_pass_timing()')
        self.assertLess(finish.index('finish_presentations()'), finish.index('drain_gpu_pass_timing()'))
        self.assertLess(finish.index('drain_gpu_pass_timing()'),
                        finish.index('m_pass_timing_recorder->finish()'))
        runtime = self.main[:self.main.index('const bool wrote_metrics = runtime_boot_recorder.write_artifacts()')]
        self.assertLess(runtime.index('renderPipeline.begin_gpu_pass_timing_presentation()'),
                        runtime.index('renderPipeline.render_frame('))
        self.assertNotIn('set_gpu_pass_timing_frame', self.main + self.pipeline)
        loop = block(self.main, 'while (!glfwWindowShouldClose(window))')
        sweep = loop.index('scenario_runner->onPreRenderWorldSweep();')
        resume = loop.index('renderPipeline.begin_gpu_pass_timing_presentation();', sweep)
        render = loop.index('renderPipeline.render_frame(', sweep)
        self.assertLess(resume, render)


class PixCaptureLegWiring(unittest.TestCase):
    def test_pix_leg_is_honest_on_opengl(self):
        capture = read(CLIENT / 'rendering/CaptureHooks.cpp')
        pix = block(block(capture, 'FrameCaptureSession BeginFrameCapture('),
                    'case CaptureBackend::PIX:')
        self.assertNotIn('->BeginCapture(', pix)
        self.assertNotIn('session.active = true', pix)
        self.assertIn('pix_unsupported()', pix)
        diagnostic = block(capture, 'std::string pix_unsupported()')
        for token in ('unsupported', 'D3D12 only', 'OpenGL', 'RenderDoc', 'Nsight'):
            self.assertIn(token, diagnostic)
        end = block(block(capture, 'FrameCaptureResult EndFrameCapture('),
                    'case CaptureBackend::PIX:')
        self.assertIn('pix_unsupported()', end)
        self.assertNotIn('->EndCapture(', end)
        self.assertNotIn('capture_started =', end)
        available = block(capture, 'bool IsCaptureSdkAvailable(')
        pix_gate = available.split('case CaptureBackend::PIX:', 1)[1].split('case ', 1)[0]
        self.assertIn('return false;', pix_gate)


class RenderPassMetadataWiring(unittest.TestCase):
    def test_lod_fades_use_the_active_temporal_resolve_and_live_video_preference(self):
        source = read(CLIENT / "rendering/RenderPipeline.cpp")
        context = block(source, "RenderContext RenderPipeline::make_gbuffer_context(")
        self.assertIn("ctx.temporal_resolve = m_taau_enabled;", context)
        self.assertIn("ctx.lod_crossfade_all = m_lod_crossfade_all;", context)
        main = read(CLIENT / "main_client.cpp")
        apply = "renderPipeline.set_lod_crossfade_all(g_systemConfig.user().lod_crossfade_all);"
        command = 'if (name == "render lod-crossfade-all")'
        self.assertIn(apply, main[:main.index(command)])
        host = block(main, command)
        self.assertIn("g_systemConfig.user().lod_crossfade_all = std::get<bool>(args[0]);", host)
        self.assertIn(apply, host)
        self.assertIn('{"lod_crossfade_all", pipeline.lod_crossfade_all()}',
                      read(CLIENT / "rendering/CaptureManifestLive.cpp"))

    def test_lod_mask_is_shared_by_mesh_glass_and_atlas_but_absent_from_shadows(self):
        for name in ("g_buffer.frag", "glass_oit.frag", "tree_impostor.frag"):
            fragment = read(ROOT / "res/shaders" / name)
            self.assertIn('#include "lod_fade.glsl"', fragment)
            self.assertIn("if (lodMasked()) discard;", fragment)
        source = read(CLIENT / "rendering/passes/GBufferPass.cpp")
        props = block(source, "void GBufferPass::geometry_pass_static_meshes(")
        self.assertIn('shader->setInt("u_lodFade", batch.fade)', props)
        self.assertIn('impostor_program->setInt("u_lodFade", atlas.fade)', props)
        glass = read(CLIENT / "rendering/rhi/gl/GlassDraw.cpp")
        self.assertIn('set_uniform(program, "u_lodFade", batch.fade)', glass)
        for name in ("shadow_map.frag", "shadow_tint.frag"):
            self.assertNotIn("lod_fade.glsl", read(ROOT / "res/shaders" / name))

    def test_frame_refresh_uses_retained_schema_and_exact_draw_totals(self):
        source = read(CLIENT / "rendering/RenderPipeline.cpp")
        refresh = compact(block(source, "void RenderPipeline::refresh_render_pass_metadata()"))
        self.assertEqual(refresh, compact("""
            m_render_pass_metadata.Refresh(
                m_screen_width, m_screen_height, m_shadow_pass->shadow_map().resolution,
                static_cast<bool>(m_gbuffer_pass->gbuffer().authored()),
                {m_last_render_pass_stats.shadow_draws,
                 m_last_render_pass_stats.terrain_draws + m_last_render_pass_stats.far_region_draws +
                     m_last_render_pass_stats.static_prop_draws -
                     m_last_render_pass_stats.static_prop_glass_draws +
                     m_last_render_pass_stats.skinned_draws + m_last_render_pass_stats.authored_draws,
                 m_last_render_pass_stats.ssao_draws, m_last_render_pass_stats.ssao_blur_draws,
                 m_last_render_pass_stats.lighting_draws, m_last_render_pass_stats.skybox_draws,
                 m_last_render_pass_stats.water_draws, m_last_render_pass_stats.particle_draws,
                 m_last_render_pass_stats.final_blits});
        """))
        header = read(CLIENT / "rendering/RenderPipeline.h")
        self.assertIn("return m_render_pass_metadata.passes();",
                      block(header, "get_last_render_pass_metadata()"))
        self.assertIn("snapshot.passes = m_render_pass_metadata.passes();", source)
        self.assertEqual(source.count("m_render_pass_metadata.Clear();"), 1)
        cache = read(CLIENT / "rendering/RenderPassMetadata.h")
        refresh_cache = block(cache, "void Refresh(")
        self.assertEqual(refresh_cache.count("BuildSchema();"), 1)
        self.assertIn("BuildSchema();", block(refresh_cache, "if (passes_.empty())"))
        self.assertNotIn("clear()", refresh_cache)
        self.assertIn("++schema_build_count_;", block(cache, "void BuildSchema()"))


class ProgramProbeBoundary(unittest.TestCase):
    @staticmethod
    def references_probe(source):
        # Include paths can be relative, angle-bracketed or supplied by a macro.
        source = re.sub(rb"\\\r?\n", b"", source)
        if b"rhi_program_probe.h" not in source.lower():
            return False
        text = source.decode("utf-8-sig", errors="replace")
        directives = re.finditer(r"^[ \t]*#[ \t]*(?:include|define)\b.*", mask_cpp(text), re.M)
        return any(re.search(r'["<](?:[^">]*[/\\])?rhi_program_probe\.h[">]',
                             text[match.start():match.end()], re.I) for match in directives)

    def test_probe_stays_out_of_production(self):
        offenders = [path.relative_to(ROOT) for path in (ROOT / "src").rglob("*")
                     if path.is_file() and self.references_probe(path.read_bytes())]
        self.assertEqual(offenders, [])

    def test_probe_include_forms(self):
        for source in (b'#include "rhi_program_probe.h"',
                       b'# include <test/rendering/rhi_program_probe.h>',
                       b'#define PROBE "../test/rendering/rhi_program_probe.h"\n#include PROBE',
                       b'#include "rhi_program_\\\nprobe.h"'):
            with self.subTest(source=source):
                self.assertTrue(self.references_probe(source))
        self.assertFalse(self.references_probe(b'#include "rendering/rhi/Program.h"'))
        self.assertFalse(self.references_probe(b'// #include "rhi_program_probe.h"'))


class ProgramCreationCoverage(unittest.TestCase):
    # Keys are relative to the client source root and name the outermost function.
    # Startup values name an anchor file, function, and call; prewarm values name
    # a call in prewarm_lazy_programs. Exemptions retain their reachability evidence.
    PROGRAM_SITES = {
        ('rendering/passes/PostPass.h', 'PostPass::init'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::startup', 'm_post_pass->init('),
        ('rendering/RenderPipeline.cpp', 'RenderPipeline::init_shaders'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::startup', 'init_shaders('),
        ('rendering/passes/WaterfallPass.cpp', 'WaterfallPass::init_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_waterfall_pass->init_shader('),
        ('rendering/passes/WaterPass.cpp', 'WaterPass::init_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_water_pass->init_shader('),
        ('rendering/passes/TaauPass.cpp', 'TaauPass::init_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_taau_pass->init_shader('),
        ('rendering/passes/SkyboxPass.cpp', 'SkyboxPass::init_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_skybox_pass->init_shader('),
        ('rendering/passes/ShadowPass.cpp', 'ShadowPass::init_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_shadow_pass->init_shader('),
        ('rendering/passes/PlantProcgenPass.cpp', 'PlantProcgenPass::init_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_plant_procgen_pass->init_shader('),
        ('rendering/passes/ParticlePass.cpp', 'ParticlePass::init_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_particle_pass->init_shader('),
        ('rendering/passes/GroundDecalPass.cpp', 'GroundDecalPass::init_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_ground_decal_pass->init_shader('),
        ('rendering/passes/DecalBoxPass.cpp', 'DecalBoxPass::init_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_decal_box_pass->init_shader('),
        ('rendering/passes/GodRaysPass.cpp', 'GodRaysPass::init_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_god_rays_pass->init_shader('),
        ('rendering/passes/AerialPass.cpp', 'AerialPass::init_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_aerial_pass->init_shader('),
        ('rendering/passes/FoliagePass.cpp', 'FoliagePass::init_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_foliage_pass->init_shader('),
        ('rendering/passes/LightingPass.cpp', 'LightingPass::init_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_lighting_pass->init_shader('),
        ('rendering/rhi/gl/DebugView.cpp', 'DebugView::init_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_debug_view_pass->init_shader('),
        ('rendering/passes/SsaoPass.cpp', 'SsaoPass::init_shaders'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_ssao_pass->init_shaders('),
        ('rendering/passes/GBufferPass.cpp', 'GBufferPass::init_geometry_shader'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_gbuffer_pass->init_geometry_shader('),
        ('rendering/passes/GBufferPass.cpp', 'GBufferPass::init_instanced_static_mesh'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::startup', 'm_gbuffer_pass->init_instanced_static_mesh('),
        ('rendering/passes/GBufferPass.cpp', 'GBufferPass::init_skinned_mesh'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::startup', 'm_gbuffer_pass->init_skinned_mesh('),
        ('rendering/passes/FoliagePass.cpp', 'FoliagePass::init_compute'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_foliage_pass->init_compute('),
        ('rendering/passes/FoliagePass.cpp', 'compile_compute_program'):
            ("startup", "rendering/RenderPipeline.cpp", 'RenderPipeline::init_shaders', 'm_foliage_pass->init_compute('),
        ('rendering/rhi/gl/Atmosphere.cpp', 'compile_compute'):
            ("prewarm", 'm_sky_lut.prewarm_gpu_compute('),
        ('rendering/rhi/gl/Atmosphere.cpp', 'Atmosphere::ensure_skyview_compute_resources'):
            ("prewarm", 'm_sky_lut.prewarm_gpu_compute('),
        ('rendering/rhi/gl/Atmosphere.cpp', 'Atmosphere::ensure_base_programs'):
            ("prewarm", 'm_sky_lut.prewarm_gpu_compute('),
        ("rendering/rhi/gl/LoadingDraw.cpp", "LoadingDraw::startup"):
            ("startup", "rendering/WorldLoadingVisualizer.cpp", "WorldLoadingVisualizer::Startup",
             "m_loading.startup("),
        ('rendering/passes/FroxelPass.cpp', 'FroxelPass::ensure_initialized'):
            ("prewarm", 'm_froxel_pass->prewarm('),
        ('rendering/passes/GlassOitPass.cpp', 'GlassOitPass::build_accum_shader'):
            ("prewarm", 'm_glass_oit_pass->prewarm('),
        ('rendering/passes/GlassOitPass.cpp', 'GlassOitPass::build_resolve_shader'):
            ("prewarm", 'm_glass_oit_pass->prewarm('),
        ('rendering/passes/LightingPass.cpp', 'LightingPass::build_lightning_overlay_shader'):
            ("prewarm", 'm_lighting_pass->prewarm_lightning_overlay('),
        ('rendering/passes/LuminanceMeterPass.cpp', 'create_compute_program'):
            ("prewarm", 'm_luminance_meter_pass->prewarm('),
        ('rendering/passes/LuminanceMeterPass.cpp', 'LuminanceMeterPass::ensure_reduce_program'):
            ("prewarm", 'm_luminance_meter_pass->prewarm('),
        ('rendering/rhi/gl/FarDraw.cpp', 'terrain_variant'):
            ("prewarm", 'm_mdi_stream.prewarm_occlusion('),
        ('rendering/passes/HizPyramidPass.cpp', 'HizPyramidPass::ensure_program'):
            ("prewarm", 'm_gbuffer_pass->prewarm_instance_culling('),
        ('rendering/passes/InstanceCullPass.cpp', 'InstanceCullPass::prepare'):
            ("prewarm", 'm_gbuffer_pass->prewarm_instance_culling('),
        ('rendering/rhi/gl/DiagnosticTargets.cpp', 'GBufferDiagnosticCapture::variant'):
            ("exempt", 'Opt-in diagnostic ids variant; developer diagnostics are off by default.'),
        ('rendering/rhi/gl/DebugView.cpp', 'DebugView::SurfaceState::variant'):
            ("exempt", 'Opt-in diagnostic surface variant; developer diagnostics are off by default.'),
        ('rendering/rhi/gl/DebugView.cpp', 'DebugView::begin_frame'):
            ("exempt", 'Opt-in identity snapshot variant; developer diagnostics are off by default.'),
        ('rendering/rhi/gl/DebugView.cpp', 'DebugView::execute'):
            ("exempt", 'Opt-in contribution view variant; developer diagnostics are off by default.'),
        ('rendering/rhi/gl/DebugView.cpp', 'DebugView::draw_without_opengl'):
            ("exempt", 'The same opt-in views on Vulkan; developer diagnostics are off by default.'),
        ('rendering/passes/LightingPass.cpp', 'LightingPass::prepare_contributions'):
            ("exempt", 'Opt-in LUMIN_DIAG_CONTRIBUTIONS variant; developer diagnostics are off by default.'),
        ('rendering/passes/GBufferPass.cpp', 'GBufferPass::execute'):
            ("exempt", 'World kits prewarm through GBufferPass::prewarm_world_draws. Only the developer kit browser or its opt-in scene capture reaches this creation, pinned below.'),
        ('rendering/passes/GBufferPass.cpp', 'GBufferPass::prewarm_world_draws'):
            ("prewarm", 'pipeline.m_gbuffer_pass->prewarm_world_draws(pipeline.m_root_path);'),
        ('rendering/passes/StaticDrawPass.cpp', 'StaticDrawPass::Impl::Impl'):
            ("exempt", 'Built by GBufferPass::prewarm_world_draws for world kits, or by the developer kit browser on its first preview; static preview constructs it eagerly at startup.'),
        ('rendering/static_preview/StaticRenderer.cpp', 'StaticRenderer::Impl::Impl'):
            ("exempt", 'Static preview eagerly builds its program in its renderer constructor, outside the world frame loop.'),
        ('rendering/rhi/gl/AtlasBake.cpp', 'CompileBakeProgram'):
            ("exempt", 'Atlas bake helper for offline tooling and startup baking, outside the world frame loop.'),
        ('rendering/rhi/gl/ProgramBinaryCache.cpp', 'LoadProgramBinary'):
            ("exempt", 'Shader cache/factory internals, also used by explicit Shader::Reload.'),
        ('rendering/rhi/gl/Program.cpp', 'Program::graphics'):
            ("exempt", 'Shader cache/factory internals, also used by explicit Shader::Reload.'),
        ('rendering/rhi/gl/Program.cpp', 'CreateCachedComputeProgram'):
            ("exempt", 'Compute program cache/factory internals; callers are classified separately.'),
        ('rendering/rhi/gl/UiPrograms.cpp', 'CreateProgram'):
            ("exempt", 'UI renderer startup through Programs::Data::create, outside the world frame loop.'),
    }

    def test_every_program_creation_has_a_live_startup_prewarm_or_exemption(self):
        sites = set()
        for path in sorted(CLIENT.rglob("*")):
            if path.suffix not in (".cpp", ".ipp", ".h"):
                continue
            relative = path.relative_to(CLIENT).as_posix()
            for function, _ in program_creation_sites(read(path)):
                sites.add((relative, function))
        for file, function in sorted(sites):
            with self.subTest(file=file, function=function):
                entry = self.PROGRAM_SITES.get((file, function))
                self.assertIsNotNone(
                    entry, f"{file}: {function}: unclassified program creation; classify it, "
                    "and if it runs after startup add it to prewarm_lazy_programs")
                if entry is not None and re.match(
                        r"(?:execute(?:$|_)|draw|render|geometry_pass)", function.split("::")[-1], re.I):
                    self.assertIn(entry[0], ("prewarm", "exempt"),
                                  f"{file}: {function}: per-frame creation needs prewarm or an explicit exemption")
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        prewarm = compact(mask_cpp(block(pipeline, "void RenderPipeline::prewarm_lazy_programs()")))
        for (file, function), entry in self.PROGRAM_SITES.items():
            with self.subTest(file=file, function=function):
                self.assertTrue((file, function) in sites,
                                f"{file}: {function}: stale registry entry has no creation site")
            with self.subTest(file=file, function=function, category=entry[0]):
                if entry[0] == "exempt":
                    self.assertTrue(entry[1].strip(), f"{file}: {function}: exemption needs a non-empty reason")
                elif entry[0] == "prewarm":
                    self.assertIn(entry[1], prewarm,
                                  f"{file}: {function}: missing prewarm_lazy_programs anchor {entry[1]}")
                elif entry[0] == "startup":
                    _, anchor_file, anchor_function, call = entry
                    source = mask_cpp(read(CLIENT / anchor_file))
                    bodies = [source[begin + 1:end] for name, _, begin, end in cpp_functions(source)
                              if name == anchor_function]
                    self.assertEqual(len(bodies), 1,
                                     f"{file}: {function}: missing or ambiguous startup function {anchor_function}")
                    self.assertTrue(call in bodies[0],
                                    f"{file}: {function}: missing startup anchor {call} in {anchor_function}")
                else:
                    self.fail(f"{file}: {function}: unknown category {entry[0]}")
        self.assertIn("for (const auto& group : kShaderVariantManifest)", prewarm)
        self.assertIn("group.prewarm(*this, ctx);", prewarm)
        self.assertLess(prewarm.index("if (ctx.frozen_replay)"), prewarm.index("group.prewarm(*this, ctx);"))

    def test_direct_entry_and_menu_prewarm_before_the_first_frame(self):
        main = block(mask_cpp(read(CLIENT / "main_client.cpp")), "int main(")
        self.assertIn("g_loading_visualizer->Startup(", main)
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        startup = compact(mask_cpp(block(pipeline, "bool RenderPipeline::startup(")))
        # Menu previews, runtime boot and direct world entry can all render without
        # WorldEntryStage::PrepareHorizon. The GPU LUT also needs its programs
        # before its timed initialization.
        self.assertIn("prewarm_lazy_programs();", startup)
        self.assertLess(startup.index("init_shaders();"), startup.index("prewarm_lazy_programs();"))
        self.assertLess(startup.index("prewarm_lazy_programs();"), startup.index("init_sky_lut();"))
        self.assertLess(startup.index("init_sky_lut();"), startup.index("m_started = true;"))

    def test_caves_keep_the_static_draw_program_without_a_kit(self):
        # The engine's own cave parts draw with no kit installed, so the program must be built
        # at startup, not at first sight of a cave, and must survive a scene with no draws.
        main = compact(read(ROOT / "src/luminumbra_client/main_client.cpp"))
        self.assertIn("g_app.audio.caveLive.Tick(", main)
        self.assertIn("renderPipeline.set_world_static_draws(true);", main)
        self.assertNotIn("set_world_static_draws(g_app.kits", main)

    def test_authored_static_draws_are_fed_only_by_the_kit_browser_and_prewarmed_world_kits(self):
        # Two feeds exist. World kits prewarm StaticDrawPass at startup and keep it. The
        # developer kit browser builds it lazily: a visible console panel under
        # DeveloperUiAllowed, or an explicit LUMIN_KIT_PREVIEW scene capture. A new
        # caller must decide its world-entry prewarm instead of joining this exemption.
        main_file = "src/luminumbra_client/main_client.cpp"
        panel_file = "src/luminumbra_client/app/KitBrowserPanel.cpp"
        references = []
        for path in sorted((ROOT / "src").rglob("*")):
            if path.suffix in (".h", ".hh", ".hpp", ".hxx", ".c", ".cc", ".cpp", ".cxx",
                               ".ipp", ".inl", ".inc", ".tpp", ".ixx", ".m", ".mm"):
                source = mask_cpp(read(path))
                for match in re.finditer(r"\bset_authored_static_draws\s*\(", source):
                    references.append((path.relative_to(ROOT).as_posix(), source, match.start()))
        files = sorted({file for file, _, _ in references})
        self.assertEqual(files, [panel_file, main_file, "src/luminumbra_client/rendering/RenderPipeline.h"],
                         "set_authored_static_draws gained a caller under src/: decide its world-entry prewarm")
        declarations = [(source, position) for file, source, position in references
                        if file.endswith("RenderPipeline.h")]
        self.assertEqual(len(declarations), 1)
        source, position = declarations[0]
        self.assertRegex(source[max(0, position - 8):position], r"void\s+$")
        self.assertIn("m_authored_draws =", block(source, "void set_authored_static_draws("))
        panel = mask_cpp(read(ROOT / panel_file))
        # Feeding happens in Submit only; Restore clears the draws again.
        self.assertIn("renderer.set_authored_static_draws(std::move(draws));",
                      block(panel, "bool KitBrowserPanel::Submit("))
        self.assertIn("renderer.set_authored_static_draws({});",
                      block(panel, "void KitBrowserPanel::Restore("))
        begin = compact(block(panel, "void KitBrowserPanel::BeginFrame("))
        # The decisions live in KitPreviewPlan (unit-tested in kit_browser_test). The panel
        # must act only on the plan: ground items may not gate Restore or the preview branch.
        self.assertIn("KitPreviewPlan::Begin( {browser.Active(), capture, sceneCapture, visible, placed != nullptr})", begin)
        self.assertIn("if (plan.stopHidden) Stop();", begin)
        self.assertIn("if (plan.restoreRenderer) Restore(renderer);", begin)
        self.assertIn("if (plan.beginCapture) { if (const auto setting = Core::ReadEnvironment(", begin)
        self.assertNotIn("browser.Active()) Restore", begin)
        submit = compact(block(panel, "bool KitBrowserPanel::Submit("))
        self.assertIn("if (KitPreviewPlan::EntersPreview(browser.Active(), count)) {", submit)
        self.assertIn("const auto failure = KitPreviewPlan::OnPreviewFailure(capture);", submit)
        self.assertIn("if (failure.restoreRenderer) Restore(renderer); if (failure.rethrow) throw;", submit)
        self.assertIn('Core::ReadEnvironment("LUMIN_KIT_PREVIEW")', read(ROOT / panel_file))
        main = compact(read(CLIENT / "main_client.cpp"))
        # main only clears draws. World kits reach the renderer through Submit, and startup
        # already built their program. An empty scene must not discard it again.
        self.assertEqual(main.count("set_authored_static_draws("),
                         main.count("renderPipeline.set_authored_static_draws({});"))
        self.assertEqual(main.count("g_app.kits.Draws("), 1)
        self.assertEqual(panel.count("set_authored_static_draws("), 3)
        self.assertIn("renderer.set_authored_static_draws(std::move(world));",
                      block(panel, "bool KitBrowserPanel::Submit("))
        # Without these calls an installed kit loads but never appears.
        structures = "g_app.kits.UpdateStructures(*world, g_camera->Position);"
        self.assertEqual(main.count(structures), 1)
        self.assertLess(main.index(structures), main.index("g_app.kits.Draws("))
        self.assertEqual(main.count(
            "g_app.kits.UpdatePlants(*foliage, chunk_scatter, g_camera->Position);"), 1)
        self.assertEqual(main.count("= g_app.kits.Cover();"), 1)
        world = "renderPipeline.set_world_static_draws(true);"
        self.assertEqual(main.count(world), 1)
        self.assertLess(main.index("g_app.kits.Load(root_dir, &InstalledKitPacks)"), main.index(world))
        self.assertLess(main.index(world), main.index("!renderPipeline.startup("))
        prewarm = compact(block(read(CLIENT / "rendering/RenderPipeline.cpp"),
                                "void RenderPipeline::prewarm_lazy_programs()"))
        self.assertIn("if (pipeline.m_world_static_draws) "
                      "pipeline.m_gbuffer_pass->prewarm_world_draws(pipeline.m_root_path);", prewarm)
        gbuffer = compact(read(CLIENT / "rendering/passes/GBufferPass.cpp"))
        self.assertEqual(gbuffer.count("m_authored_pass.reset();"), 2)
        self.assertIn("if (!m_keep_authored_pass) m_authored_pass.reset();", gbuffer)
        self.assertEqual(main.count("kitBrowser.BeginFrame("), 1)
        self.assertIn("kitBrowser.BeginFrame( renderPipeline, currentState == GameState::IN_GAME && "
                      "DeveloperUiAllowed(g_app) && developerConsole.Widgets().Visible(\"assets.kits\"), "
                      "currentState == GameState::IN_GAME && g_app.capture.scene_active, "
                      "kitGround.Snapshot(currentState == GameState::IN_GAME && gameSession ? "
                      "&gameSession->GetGroundObjects() : nullptr));", main)

    def test_scanner_masks_literals_and_attributes_lambdas_and_constructor_members(self):
        source = r'''// std::make_unique<Shader>(ignored);
            const char* text = "CreateCachedComputeProgram(ignored)";
            const char* raw = R"code({ glCreateProgram; " std::make_unique<Shader>(ignored); })code";
            AttributedGl::Program create_compute_program(const char* text);
            AttributedGl::Program create_compute_program(const char* text) {
                return CreateCachedComputeProgram(text).program;
            }
            struct StaticDrawPass::Impl {
                Shader kernel;
                explicit Impl(Path root) : kernel(root, root) {}
                void execute() {
                    auto build = [&] { return std::make_unique<Rendering::Shader>(a, b); };
                    std::make_unique<Shader>(a, b);
                    create_compute_program(text);
                    compile_compute(text);
                    compile_compute_program(text);
                    AttributedGl::CreateProgram(glCreateProgram);
                    std::make_unique<StaticDrawPass>(root);
                }
            };
        '''
        owners = [name for name, _ in program_creation_sites(source)]
        self.assertEqual(owners, ["create_compute_program", "StaticDrawPass::Impl::Impl"] +
                         ["StaticDrawPass::Impl::execute"] * 7)


class Gl3FramebufferFailureWiring(unittest.TestCase):
    def setUp(self):
        self.source = read(CLIENT / "ui/gl3/RmlUi_Renderer_GL3.cpp")
        self.adapter = read(CLIENT / "rendering/rhi/gl/Ui.cpp")
        self.contract = read(CLIENT / "rendering/rhi/Ui.h")
        self.header = read(CLIENT / "ui/gl3/RmlUi_Renderer_GL3.h")

    def renderer(self, name):
        return block(self.source, f"RenderInterface_GL3::{name}(")

    def stack(self, name):
        return block(self.source, f"RenderInterface_GL3::RenderLayerStack::{name}(")

    def test_partial_allocations_share_one_cleanup_before_failure_returns(self):
        create = block(self.adapter, "static bool CreateFramebuffer(")
        cleanup = block(create, "const auto cleanup =")
        partial = compact(block(cleanup, "FramebufferData partial_fb"))
        for member in ("width", "height", "framebuffer", "color_tex_buffer",
                       "color_render_buffer", "depth_stencil_buffer"):
            self.assertIn(f".{member} = {member}", partial)
        self.assertIn(".owns_depth_stencil_buffer = !shared_depth_stencil_buffer", partial)
        self.assertIn("DestroyFramebuffer(partial_fb);", cleanup)
        for binding in ("glBindFramebuffer(GL_FRAMEBUFFER, 0);",
                        "glBindTexture(GL_TEXTURE_2D, 0);",
                        "glBindRenderbuffer(GL_RENDERBUFFER, 0);"):
            self.assertGreater(cleanup.index(binding), cleanup.index("DestroyFramebuffer("))
        self.assertIn("out_fb = {};", cleanup)
        failure = block(create, "if (framebuffer_status != GL_FRAMEBUFFER_COMPLETE)")
        self.assertIn("Rml::Log::Message", failure)
        self.assertLess(failure.index("cleanup();"), failure.index("return false;"))
        self.assertGreater(create.index("out_fb.framebuffer = framebuffer;"),
                           create.index("if (framebuffer_status != GL_FRAMEBUFFER_COMPLETE)"))
        # Zero names stop before binding or allocating storage on a default object.
        for name, generator in (("framebuffer", "glGenFramebuffers"),
                                ("color_tex_buffer", "glGenTextures"),
                                ("color_render_buffer", "glGenRenderbuffers"),
                                ("depth_stencil_buffer", "glGenRenderbuffers")):
            with self.subTest(name=name):
                refused = compact(block(create, f"if (!{name})"))
                self.assertEqual(refused, "cleanup(); return false;")
                self.assertLess(create.index(f"{generator}(1, &{name});"),
                                create.index(f"if (!{name})"))
                self.assertLess(create.index(f"if (!{name})"),
                                create.index(f', {name});', create.index(f"if (!{name})")))

    def test_shared_depth_stencil_is_deleted_only_by_its_owner(self):
        destroy = block(self.adapter, "static void DestroyFramebuffer(FramebufferData& fb) {")
        self.assertRegex(compact(destroy),
                         r"if \(fb.owns_depth_stencil_buffer && fb.depth_stencil_buffer\)\s*"
                         r"(?:\{\s*)?glDeleteRenderbuffers\(1, &fb.depth_stencil_buffer\);")
        self.assertTrue(compact(destroy).endswith("fb = {};"))
        teardown = self.stack("DestroyFramebuffers")
        self.assertIn("canvas.destroy_target(fb);", teardown)
        self.assertIn("shared_depth_stencil = {};", teardown)
        self.assertIn("layer_framebuffers.clear();", teardown)

    def test_layer_retries_failed_slots_and_keeps_balanced_handles(self):
        push = self.stack("PushLayer")
        append = block(push, "if (layers_size == (int)fb_layers.size())")
        self.assertIn("fb_layers.push_back(RmlGfx::Target{});", append)
        self.assertIn("layer_framebuffers.emplace_back();", append)
        self.assertNotIn("create_target", append)
        retry = block(push, "if (!fb.IsValid())")
        success = block(retry, "if (canvas.create_target(")
        self.assertIn("shared_depth_stencil = fb.depth_stencil_buffer;", success)
        self.assertIn("RmlGfx::Target& fb = fb_layers[static_cast<std::size_t>(layers_size)];", push)
        self.assertIn("true, shared_depth_stencil)",
                      compact(retry))
        self.assertLess(push.index("if (!fb.IsValid())"), push.index("layers_size += 1;"))
        self.assertNotIn("return", retry)
        self.assertIn("return GetTopLayerHandle();", push)
        self.assertIn("layers_size -= 1;", self.stack("PopLayer"))
        self.assertEqual(compact(block(self.contract, "bool IsValid() const")),
                         "return static_cast<bool>(framebuffer);")
        self.assertEqual(compact(self.stack("IsLayerUsable")), "return GetLayer(layer).IsValid();")

    def test_fallback_bindings_are_cached_per_push_without_scanning_layers(self):
        push = compact(self.stack("PushLayer"))
        self.assertIn("layer_framebuffers[static_cast<std::size_t>(layers_size)] = "
                      "fb.IsValid() ? fb.framebuffer : "
                      "(layers_size > 0 ? "
                      "layer_framebuffers[static_cast<std::size_t>(layers_size - 1)] : Luminumbra::Rendering::Rhi::TargetHandle{});", push)
        binding = self.stack("GetLayerFramebuffer")
        self.assertIn("return layer_framebuffers[layer];", binding)
        for body in (push, binding):
            self.assertNotRegex(body, r"\b(?:for|while)\s*\(")
        # Covers a usable target, an invalid target above a usable ancestor, and no ancestor.
        targets = [0, 0, 31, 0, 0, 47, 0]
        cached = []
        for target in targets:
            cached.append(target if target else (cached[-1] if cached else 0))
        self.assertEqual(cached, [0, 0, 31, 31, 31, 47, 47])

    def test_failed_top_layer_suppresses_content_before_any_gl_changes(self):
        self.assertIn("bool HasUnusableTopLayer() const;", self.header)
        self.assertEqual(compact(self.stack("HasUnusableTopLayer")),
                         "return layers_size > 0 && "
                         "!fb_layers[static_cast<std::size_t>(layers_size - 1)].IsValid();")
        geometry = self.renderer("RenderGeometry")
        geometry_guard = ("if (texture != TexturePostprocess && "
                          "render_layers.HasUnusableTopLayer())")
        self.assertEqual(compact(block(geometry, geometry_guard)), "return;")
        self.assertLess(geometry.index(geometry_guard), geometry.index("canvas.geometry(handle)"))
        shader = compact(self.renderer("RenderShader"))
        self.assertTrue(shader.startswith(
            "RMLUI_ASSERT(shader_handle && geometry_handle); "
            "if (render_layers.HasUnusableTopLayer()) { return; }"))
        mask = compact(self.renderer("RenderToClipMask"))
        self.assertTrue(mask.startswith("if (render_layers.HasUnusableTopLayer()) { return; }"))
        self.assertLess(mask.index("return;"), mask.index("canvas.begin_clip("))

    def test_texture_storage_errors_delete_and_unbind_before_returning_failure(self):
        create = block(self.adapter, "static GLuint CreateTexture(")
        drain = "for (int attempt = 0; attempt < 16 && glGetError() != GL_NO_ERROR; ++attempt)"
        self.assertIn(drain, compact(create))
        storage = create.index("glTexImage2D(")
        check = create.index("if (glGetError() != GL_NO_ERROR)")
        self.assertLess(create.index("for (int attempt"), storage)
        self.assertLess(storage, check)
        self.assertLess(check, create.index("glTexParameteri("))
        self.assertEqual(compact(block(create, "if (glGetError() != GL_NO_ERROR)")),
                         "glDeleteTextures(1, &texture_id); "
                         "glBindTexture(GL_TEXTURE_2D, 0); return 0;")

    def test_postprocess_retries_consume_failure_and_only_allocate_requested_targets(self):
        ensure = self.stack("EnsureFramebufferPostprocess")
        failed = block(ensure, "if (!fb.IsValid() &&")
        self.assertIn("!canvas.create_target(fb, width, height, 0,", compact(ensure))
        self.assertEqual(compact(failed), "return fb;")
        self.assertEqual(ensure.count("canvas.create_target("), 1)
        targets = self.stack("HasPostprocessTargets")
        self.assertIn("count >= 1 && count <= 3", targets)
        self.assertIn("for (int index = 0; index < count; ++index)", targets)
        self.assertEqual(compact(block(targets, "if (!EnsureFramebufferPostprocess(index).IsValid())")),
                         "return false;")
        self.assertEqual(compact(self.stack("HasBlendMask")),
                         "return EnsureFramebufferPostprocess(3).IsValid();")

    def test_clears_require_the_layer_itself_and_end_frame_always_unwinds(self):
        for name, handle in (("BeginFrame", "render_layers.GetTopLayerHandle()"),
                             ("PushLayer", "layer_handle")):
            body = self.renderer(name)
            guard = block(body, f"if (render_layers.IsLayerUsable({handle}))")
            self.assertIn("canvas.clear();", guard)
            self.assertEqual(body.count("canvas.clear();"), 1)
        end = self.renderer("EndFrame")
        guard = block(end, "if (render_layers.IsLayerUsable(render_layers.GetTopLayerHandle()) &&")
        self.assertIn("render_layers.HasPostprocessTargets(1)", compact(end))
        for call in ("canvas.resolve(", "DrawFullscreenQuad();"):
            self.assertIn(call, guard)
            self.assertEqual(end.count(call), 1)
        self.assertNotIn("render_layers.EndFrame();", guard)
        self.assertIn("} else { canvas.window(); } "
                      "render_layers.EndFrame();", compact(end))
        self.assertGreater(end.index("render_layers.EndFrame();"), end.index("DrawFullscreenQuad();"))
        self.assertGreater(end.index("canvas.end();"), end.index("render_layers.EndFrame();"))

    def test_blits_and_composites_refuse_invalid_sources_and_destinations(self):
        blit = self.renderer("BlitLayerToPostprocessPrimary")
        guard = block(blit, "if (!render_layers.IsLayerUsable(layer_handle) ||")
        self.assertEqual(compact(guard), "return false;")
        self.assertIn("!render_layers.HasPostprocessTargets(1)", blit)
        self.assertLess(blit.index("return false;"), blit.index("canvas.resolve("))
        self.assertTrue(compact(blit).endswith("return canvas.resolve(source, destination);"))
        composite = self.renderer("CompositeLayers")
        guard = block(composite, "if (!render_layers.IsLayerUsable(source_handle) ||")
        for condition in ("!render_layers.IsLayerUsable(destination_handle)",
                          "!BlitLayerToPostprocessPrimary(source_handle)", "!RenderFilters(filters)"):
            self.assertIn(condition, compact(composite))
        self.assertIn("render_layers.GetLayerFramebuffer(render_layers.GetTopLayerHandle())", guard)
        self.assertTrue(compact(guard).endswith("return;"))
        self.assertLess(composite.index("return;"), composite.index("DrawFullscreenQuad();"))
        for declaration in ("bool BlitLayerToPostprocessPrimary(", "bool RenderFilters("):
            self.assertIn(declaration, self.header)

    def test_each_filter_checks_all_its_targets_before_rendering(self):
        filters = self.renderer("RenderFilters")
        for kind, requirement in (("Passthrough", "!render_layers.HasPostprocessTargets(2)"),
                                  ("Blur", "!render_layers.HasPostprocessTargets(2)"),
                                  ("DropShadow", "!render_layers.HasPostprocessTargets(filter.sigma >= 0.5f ? 3 : 2)"),
                                  ("ColorMatrix", "!render_layers.HasPostprocessTargets(2)"),
                                  ("MaskImage", "!render_layers.HasPostprocessTargets(2) || !render_layers.HasBlendMask()")):
            with self.subTest(kind=kind):
                case = block(filters, f"case FilterType::{kind}:")
                self.assertEqual(compact(block(case, f"if ({requirement})")), "return false;")
                self.assertTrue(compact(case).startswith(f"if ({requirement})"))
                self.assertLess(case.index("return false;"), case.index("UseProgram(" if kind != "Blur"
                                                                           else "canvas.blend(false)"))
        self.assertTrue(compact(filters).endswith("return true;"))

    def test_save_targets_are_checked_before_texture_allocation_or_drawing(self):
        texture = self.renderer("SaveLayerAsTexture")
        mask = self.renderer("SaveLayerAsMaskImage")
        for body, count in ((texture, 2), (mask, 1)):
            guard = block(body, "if (!render_layers.IsLayerUsable(render_layers.GetTopLayerHandle()) ||")
            self.assertIn(f"!render_layers.HasPostprocessTargets({count})", body)
            self.assertIn("return {};", guard)
            self.assertIn("render_layers.GetLayerFramebuffer(render_layers.GetTopLayerHandle())", guard)
            self.assertLess(body.index("return {};"), body.index("DrawFullscreenQuad();") if body is mask
                            else body.index("canvas.create_texture("))
        self.assertIn("!render_layers.HasBlendMask()", mask)
        self.assertIn("!BlitLayerToPostprocessPrimary(render_layers.GetTopLayerHandle())", mask)
        failure = block(texture, "if (!BlitLayerToPostprocessPrimary(")
        self.assertLess(failure.index("canvas.release_texture(render_texture);"), failure.index("return {};"))
        self.assertIn("return {};", block(texture, "if (render_texture == 0)"))

    def test_all_layer_binds_use_the_fallback_helper(self):
        self.assertNotRegex(self.source, r"Get(?:Top)?Layer\([^;]*?\)\.framebuffer")
        for name in ("BeginFrame", "PushLayer", "PopLayer", "CompositeLayers",
                     "SaveLayerAsTexture", "SaveLayerAsMaskImage"):
            with self.subTest(name=name):
                body = self.renderer(name)
                self.assertRegex(body, r"canvas\.bind\(\s*"
                                 r"render_layers.GetLayerFramebuffer\(")


class FrameAttributionWiring(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.main = read(CLIENT / "main_client.cpp")
        cls.foliage = read(CLIENT / "rendering/passes/FoliagePass.cpp")
        cls.pass_header = read(CLIENT / "rendering/passes/FoliagePass.h")
        cls.header = read(CLIENT / "app/FrameAttribution.h")
        cls.collector = read(CLIENT / "app/FrameAttribution.cpp")

    def test_preview_restore_precedes_reload_and_gameplay_foliage(self):
        restore = self.main.index("if (worldgenPreview->active() &&")
        reload = self.main.index("const auto settle_workload_reload =")
        scatter = [match.start() for match in re.finditer(
            re.escape("UpdateFoliageScatter(g_app,"), self.main)]
        self.assertEqual(len(scatter), 3)
        preload_definition = self.main.index("auto wait_for_world_presentation =")
        activation_definition = self.main.index("auto activate_loaded_world =")
        preload_scatter = [position for position in scatter
                           if preload_definition < position < activation_definition]
        self.assertEqual(len(preload_scatter), 1)
        # The definition precedes the loop; its staged invocation follows restoration.
        advance = self.main.index("world_entry.advance(",
                                  self.main.index("if (world_entry.state() == WorldEntryState::Requested)"))
        self.assertLess(restore, advance)
        self.assertLess(restore, reload)
        for position in (position for position in scatter if position not in preload_scatter):
            self.assertLess(restore, position)
        self.assertLess(restore, self.main.index("RenderMenuScreens(g_app,"))
        self.assertIn("UpdateFoliageScatter(g_app,", block(self.main,
                      "const auto settle_workload_reload ="))
        self.assertLess(reload, self.main.index("if (!settle_workload_reload())"))

    def test_render_bucket_receives_exclusive_time_and_feeds_outputs(self):
        main = compact(self.main)
        self.assertIn("rb_render_bucket_ms = Attribution::exclusive_parent_ms("
                      "rb_render_call_ms, render_foliage_before, foliage_scope.snapshot().rebuild_ms);",
                      main)
        self.assertIn(".render = rb_render_bucket_ms", main)
        self.assertRegex(main, r"rb_stream_ms, rb_render_bucket_ms, _presentMs, _other,")
        self.assertIn("rb_render_call += rb_render_call_ms;", main)

    def test_slow_frame_keeps_far_reporting_with_exclusive_attribution(self):
        slow = compact(block(self.main, "if (_wallMs > 12.0"))
        self.assertIn("const auto slow_far = renderPipeline.far_world_reporting_state();", slow)
        self.assertIn("frame_attribution_enabled ? buckets.other(_wallMs, phase_scope.snapshot())", slow)
        self.assertRegex(slow, r"rb_stream_ms, rb_render_bucket_ms, _presentMs, _other,")
        for field in ("far_requested", "far_effective", "far_refusal", "far_suppressed",
                      "far_submission_refusal", "far_settled"):
            self.assertIn(field + "={}", slow)
        for value in ("FarWorldModeName(slow_far.selection.requested)",
                      "FarWorldModeName(slow_far.selection.effective)",
                      "FarWorldRefusalName(slow_far.selection.refusal)",
                      "FarWorldReportSuppressed(slow_far)",
                      "FarWorldSubmissionRefusalName( slow_far.submission_refusal)",
                      "slow_far.coverage_settled"):
            self.assertIn(value, slow)
        self.assertIn("foliage_frame.rebuild_ms, rb_menu_ms, rb_ui_ms,", slow)
        self.assertIn('"foliage={:.1f} menu={:.1f} ui={:.1f} | "', slow)
        self.assertIn("foliage-split:", slow)
        self.assertIn('"scratch_bytes={} backlog={} path={} fallback={} dirty_columns={} "', slow)
        self.assertIn("Attribution::fallback_name(foliage_attribution.fallback), "
                      "foliage_attribution.dirty_columns,", slow)

    def test_collection_and_split_log_require_explicit_opt_in(self):
        main = compact(self.main)
        self.assertIn('frame_csv_enabled = HasCommandLineFlag(argc, argv, "--frame-attribution-csv")', main)
        self.assertIn('frame_attribution_enabled = frame_csv_enabled || '
                      'HasCommandLineFlag(argc, argv, "--frame-attribution");', main)
        self.assertIn("FoliageFrameScope foliage_scope(frame_attribution_enabled);", main)
        self.assertIn("StageTimer menu_timer(rb_menu_ms, frame_attribution_enabled);", main)
        self.assertRegex(main, r'if \(frame_attribution_enabled\) LUMINUMBRA_CORE_WARN\(\s*"\s*foliage-split:')
        self.assertIn("explicit FoliageFrameScope(bool enabled = false);", self.header)
        self.assertIn("current_foliage_frame() = enabled ? &m_frame : nullptr;", self.collector)
        self.assertRegex(compact(self.foliage),
                         r"if \(collect_attribution\) \{ // Diagnostic[^\n]*? "
                         r"Attribution::ScatterSignature components\{\};")

    def test_budget_admission_precedes_recording_and_bounds_failure_without_evidence(self):
        main = compact(self.main)
        admission = main.index('Measurement::benchmark_observation_frames(')
        self.assertLess(admission, main.index('std::unique_ptr<Measurement::FarBudgetMeasurement>'))
        self.assertLess(admission, main.index('start_world_load'))
        self.assertLess(admission, main.index('RuntimeBootMetricsRecorder runtime_boot_recorder('))
        self.assertIn('action.name == "reload" || action.name == "enter_world"', main)
        self.assertIn('static_cast<std::size_t>(std::max(1, runtime_boot_frames))', main)
        self.assertIn('Render benchmark admission refused: {}', main)
        wait = block(self.main, 'const auto wait_for_uploads =')
        bounded = block(wait, 'if (frame_budget &&')
        for fragment in ('exit_code = 2;', 'glfwSetWindowShouldClose(window, GLFW_TRUE);',
                         'return false;', 'LUMINUMBRA_CORE_ERROR'):
            self.assertIn(fragment, bounded)
        self.assertNotIn('WriteCapture', bounded)
        self.assertNotIn('write_capture', bounded)
        self.assertIn('!frame_budget->observe(!waiting) || wait.failed()', wait)
        self.assertIn('"benchmark_warmup", g_app.capture.render_benchmark_path, '
                      '&warmup_upload_budget)', main)
        self.assertIn('"benchmark_capture", g_app.capture.render_benchmark_path, '
                      '&capture_upload_budget)', main)
        reload_failure = block(self.main, 'if (reload_settling_pending)')
        self.assertIn('exit_code = 2;', reload_failure)
        self.assertIn('break;', reload_failure)
        self.assertNotIn('WriteCapture', reload_failure)

    def test_reload_drains_all_gates_before_resuming_script(self):
        load = block(self.main, 'const auto settle_workload_reload =')
        for fragment in ('const Measurement::ReloadWaterPause water_pause(*world);',
                         'Measurement::ReloadSettlingWatchdog watchdog;',
                         'world->update(', 'UpdateFoliageScatter(',
                         'renderPipeline.render_frame(', 'benchmark_queries->checkpoint_passes();',
                         'glfwPollEvents();',
                         'Measurement::reload_residency_observed(reload_settling_passes,',
                         'budget.update_interval_frames)',
                         'streaming.quiescent()', 'uploads.terrain_upload_candidates == 0',
                         'uploads.water_upload_candidates == 0',
                         '(!foliage || !foliage->build_pending())',
                         'gameSession->GetRegionSchedulerFault()',
                         'watchdog.waiting(', 'watchdog.failed()'):
            self.assertIn(fragment, load)
        self.assertIn('reload_settling_pending = reload && !scenario_failed;', self.main)
        self.assertLess(self.main.index('switch (currentState)'),
                        self.main.index('if (reload_settling_pending)'))
        self.assertLess(self.main.index('if (reload_settling_pending)'),
                        self.main.index('if (currentState != GameState::WORLD_LOADING)'))
        self.assertNotIn('TickSimulation(', load)
        self.assertNotIn('glfwSwapBuffers(', load)
        self.assertNotIn('window_host.present()', load)
        self.assertNotIn('workload_frame_records.append', load)
        writer = read(CLIENT / 'app/RenderBenchmarkReport.h')
        self.assertIn('workload_observation_json', writer)
        self.assertIn('{"settling_passes", reload_settling_passes}', self.main)

    def test_entry_charges_uncached_scatter_to_the_water_budget_before_rendering(self):
        update = block(self.main, "static void UpdateFoliageScatter(")
        call = update.index("g_app.foliage.columns.update(")
        self.assertIn("admit, need_water", compact(update[call:]))
        preload = block(self.main, "auto wait_for_world_presentation =")
        # The water part is pumped in slices and ends the frame, so the shared
        # budget starts again for the scatter that follows it.
        water = preload.index("PresentInitialWaterNear(")
        scatter = preload.index("UpdateFoliageScatter(g_app,")
        render = preload.index("renderPipeline.render_frame(")
        self.assertRegex(preload[water:scatter],
                         r"if \(!prepared \|\| entry_water_prepared\)\s*return true;")
        self.assertIn("std::ref(work)", preload[scatter:render])
        self.assertRegex(preload[scatter:render], r"if \(yield_before_render\(\)\)\s*return true;")

    def test_all_foliage_update_callers_supply_free_camera(self):
        calls = re.findall(r"UpdateFoliageScatter\(g_app,(.*?)\);", self.main, re.S)
        self.assertEqual(len(calls), 3)
        preload = block(self.main, 'auto wait_for_world_presentation =')
        preload_calls = re.findall(r"UpdateFoliageScatter\(g_app,(.*?)\);", preload, re.S)
        self.assertEqual(len(preload_calls), 1)
        self.assertEqual(compact(preload_calls[0]),
                         "root_dir, scenario_config, g_camera.get(), gameSession.get(), "
                         "renderPipeline, false, scatter_ms, foliage_ms, std::ref(work)")
        gameplay_calls = [call for call in calls if call != preload_calls[0]]
        self.assertEqual(len(gameplay_calls), 2)
        for call in gameplay_calls:
            self.assertEqual(compact(call),
                             "root_dir, scenario_config, g_camera.get(), gameSession.get(), "
                             "renderPipeline, g_app.hud.freeCamera.active(), " +
                             ("scatter_ms, foliage_ms" if "rb_scatter_ms" not in call
                              else "rb_scatter_ms, rb_foliage_ms"))

    def test_foliage_column_cache_carries_admission_budget_and_defers_water_capture(self):
        sig_start = self.main.index("static void UpdateFoliageScatter(")
        header = self.main[sig_start:self.main.index("{", sig_start)]
        update = block(self.main, "static void UpdateFoliageScatter(")
        self.assertIn("const std::function<bool()>& admit = nullptr", header)
        self.assertIn("StageTimer scatter_timer(rb_scatter_ms, true);", update)
        call = update.index("g_app.foliage.columns.update(")
        guard = update.index("if (!g_app.foliage.columns.complete())", call)
        stop = update.index("scatter_timer.stop();", call)
        rebuild = update.index("foliage->rebuild_instances(", call)
        plants = update.index("g_app.kits.UpdatePlants(", call)
        self.assertIn("admit, need_water", compact(update[call:guard]))
        self.assertIn("return;", update[guard:stop])
        self.assertLess(guard, stop)
        self.assertLess(stop, rebuild)
        self.assertLess(rebuild, plants)
        self.assertIn("foliage->contributes_to_scatter(column, g_camera->Position)", update)
        self.assertIn("g_app.kits.NeedsPlants(*foliage, column, g_camera->Position)", update)
        self.assertIn("foliage->has_finished_ground_samples(column)", update)
        surface = read(CLIENT / "rendering/FoliageSurface.cpp")
        cache = block(surface, "FoliageColumnCache::update(")
        miss = cache.index("if (miss)")
        miss_guard = cache.index("if (admit && !admit())", miss)
        terrain = cache.index("TerrainColumn(world, chunk->get_coords())", miss)
        self.assertLess(miss_guard, terrain)
        self.assertIn("return visible;", cache[miss_guard:terrain])
        self.assertLess(cache.index("entries.emplace("), cache.index("visible.resize(count);"))
        self.assertLess(cache.index("visible.resize(count);"), cache.index("last_complete = true;"))
        observe = block(surface, "FoliageWaterStamp::observe(")
        self.assertIn("selected->water_geometry_revision()", observe)
        self.assertNotIn("water_revision()", observe)
        finished = block(self.foliage, "FoliagePass::finished_ground_samples(")
        self.assertIn("if (refresh_water_mask(chunk, surface_key))", finished)
        self.assertIn("cached->second.visibility_dirty = true;", finished)

    def test_capture_simulation_decision_covers_ticks_physics_and_water(self):
        main = compact(self.main)
        self.assertIn('const bool fixed_view_capture = benchmark_v3 && !traversal && '
                      'g_app.capture.profile_fly_seconds <= 0.0 && '
                      'g_app.capture.timelapse_frames <= 0;', main)
        self.assertIn('const bool simulate_frame = !timelapse_held && !scenario_config.temporal_audit && Measurement::frame_simulation_enabled('
                      'benchmark_v4, traversal.has_value(), fixed_view_capture, measuring_v3, '
                      'g_app.hud.paused, g_app.capture.timeScale);', main)
        self.assertIn('const bool advance_frame_simulation = !timelapse_held && !scenario_config.temporal_audit && (!g_rb_active || simulate_frame);', main)
        session = block(self.main, 'if (!scenario_config.networked_session_smoke())')
        ticking = block(session, 'if (simulate_frame)')
        self.assertEqual(session.count('gameSession->TickSimulation('),
                         ticking.count('gameSession->TickSimulation('))
        self.assertEqual(ticking.count('gameSession->TickSimulation('), 4)
        physics = block(self.main, 'if (advance_frame_simulation)')
        self.assertIn('physics->update(deltaTime * g_app.capture.timeScale);', physics)
        self.assertIn('g_localPlayer && !benchmark_v4 && advance_frame_simulation)', main)
        self.assertIn('g_app.capture.profile_fly_seconds > 0.0 && g_localPlayer && g_camera && '
                      'advance_frame_simulation)', main)
        anchors = block(session, 'if (advance_frame_simulation)')
        # The camera's, the player's, and the spawn point's while real animals are photographed.
        self.assertEqual(anchors.count('SetLocalPlayerSimulationPosition('), 3)
        self.assertIn('if (PhotographsWildlife(g_app, gameSession.get())) '
                      'gameSession->SetLocalPlayerSimulationPosition( '
                      'gameSession->GetMetadata().spawnPoint, true);', compact(anchors))
        # The streaming call stays outside the tick gate on held warmup/menu frames.
        self.assertNotIn('GetWorldSystem()->update(', ticking)
        self.assertIn('gameSession->GetWorldSystem()->update(gameSession->GetRegistry(), '
                      'streaming_position, gameSession->GetPhysicsSystem(), '
                      'advance_frame_simulation);', compact(session))
        settling = compact(block(self.main, 'const auto settle_workload_reload ='))
        self.assertIn('world->update(gameSession->GetRegistry(), g_camera->Position, '
                      'gameSession->GetPhysicsSystem(), /*advance_simulation=*/false);', settling)
        world = read(ROOT / 'src/luminumbra_common/systems/SHIELD_WorldSystem.cpp')
        single = block(world, 'void SHIELD_WorldSystem::update(entt::registry& registry,')
        self.assertIn('update(registry, std::vector<Vec3>{camera_position}, physics_system, '
                      'advance_simulation);', compact(single))
        multi = block(world, 'const std::vector<Vec3>& anchor_positions,')
        water = block(multi, 'if (advance_simulation && m_water_system)')
        self.assertEqual(compact(water),
                         'm_water_system->update(registry, m_streaming_state.chunks);')
        self.assertEqual(multi.count('m_water_system->update('), water.count('m_water_system->update('))
        for fragment in ('publish_completed_generation_jobs(', 'update_chunk_activation(',
                         'dispatch_deferred_meshing(', 'refresh_chunk_collisions_batch('):
            self.assertIn(fragment, multi)
            self.assertNotIn(fragment, water)
        header = read(ROOT / 'src/luminumbra_common/systems/SHIELD_WorldSystem.h')
        self.assertEqual(header.count('bool advance_simulation = true'), 2)

    def test_capture_simulation_policy_handles_held_and_live_frames(self):
        source = compact(block(read(CLIENT / 'app/RenderWorkload.h'),
                               'inline bool frame_simulation_enabled('))
        rules = re.findall(r'(?:if \(([^()]*)\) )?return ([^;]+);', source)
        self.assertEqual(len(rules), 3)
        for workload, traversal, fixed in ((True, True, False), (False, True, False),
                                           (False, False, True), (False, False, False)):
            for measuring in (False, True):
                for paused in (False, True):
                    for scale in (-1.0, 0.0, 0.5, 1.0, 16.0, float('nan')):
                        values = dict(workload_capture=workload, traversal_capture=traversal,
                                      fixed_view_capture=fixed, measuring=measuring,
                                      paused=paused, time_scale=scale)
                        for condition, returned in rules:
                            if not condition or cpp_expression(condition, **values):
                                actual = cpp_expression(re.sub(r'(?<=\d)f\b', '', returned), **values)
                                break
                        expected = (measuring and not paused if workload else
                                    measuring if traversal else not fixed and scale > 0)
                        with self.subTest(**values):
                            self.assertEqual(actual, expected)

    def test_const_scope_token_keeps_registered_observations_mutable(self):
        scope = compact(block(self.header, "class FoliageFrameScope"))
        self.assertIn("mutable FoliageFrame m_frame{};", scope)
        self.assertIn("current_foliage_frame() = enabled ? &m_frame : nullptr;", self.collector)
        self.assertIn("const Attribution::FoliageFrameScope foliage_scope", self.main)

    def test_const_scope_observations_have_mutable_storage(self):
        # Writes through the registered pointer must remain defined for const
        # scope tokens; runtime assertions alone cannot reliably expose this UB.
        scope = compact(block(self.header, "class FoliageFrameScope"))
        self.assertRegex(scope, r"\bmutable FoliageFrame m_frame\s*\{\s*\}\s*;")
        self.assertEqual(compact(block(scope, "const FoliageFrame& snapshot() const")),
                         "return m_frame;")

    def test_benchmark_does_not_enable_foliage_input_hashing(self):
        update = compact(block(self.main, "static void UpdateFoliageScatter("))
        self.assertIn("foliage->set_evidence_enabled(scenario_config.foliage_visual_smoke() && "
                      "!g_app.capture.play_paths);", update)
        self.assertNotIn("render_benchmark_path", update)

    def test_menu_input_ownership_and_exclusive_attribution_share_the_call(self):
        main = compact(self.main)
        self.assertRegex(main, r"RenderMenuScreens\([^;]*menuPreviewState, uiInputRouter\); "
                         r"menu_timer.stop\(\); rb_menu_ms = Attribution::exclusive_parent_ms\("
                         r" rb_menu_ms, menu_foliage_before, foliage_scope.snapshot\(\).rebuild_ms\);")
        menu = compact(block(read(CLIENT / "app/MenuScreens.cpp"), "void RenderMenuScreens("))
        self.assertTrue(menu.startswith(
            "const bool previewMouseAllowed = previewState.UpdateInputOwnership(inputRouter);"))

    def test_cached_menu_retains_input_ownership_and_scene_state(self):
        header = read(CLIENT / "app/MenuScreens.h")
        state = block(header, "struct MenuSceneState : MenuPreviewState")
        self.assertIn("MenuSceneSchedule schedule;", state)
        self.assertIn("MenuSceneImage scene_image;", state)
        self.assertIn("MenuSceneState& previewState,", header)
        self.assertIn("const UiInputRouter& inputRouter", header)
        self.assertIn("MenuSceneState menuPreviewState;", self.main)
        menu = block(read(CLIENT / "app/MenuScreens.cpp"), "void RenderMenuScreens(")
        self.assertLess(menu.index("UpdateInputOwnership(inputRouter)"),
                        menu.index("schedule.update(now, key, interactive)"))
        self.assertIn("previewMouseAllowed &&", menu)
        self.assertIn("interactive = true;", block(menu, "if (previewState.dragging)"))

    def test_poll_attribution_keeps_ownership_refresh_and_registered_overlays(self):
        start = self.main.index("const auto _rb_poll_t0")
        poll_end = self.main.index("glfwPollEvents();", start)
        poll = self.main[start:poll_end]
        self.assertIn("poll_phases_before = Attribution::phase_total_ms();", poll)
        self.assertIn("poll_foliage_before = foliage_scope.snapshot().rebuild_ms;", poll)
        self.assertIn("RefreshInputOwnership(window);", poll)
        after_poll = compact(self.main[poll_end:])
        self.assertTrue(after_poll.startswith("glfwPollEvents(); RefreshInputOwnership(window);"))
        self.assertIn("developerConsole.Draw(developerFrame);", self.main)
        self.assertNotIn("DrawFrameStatusOverlays(", self.main)
        self.assertNotIn("DrawGpuProfilerOverlay(", self.main)
        self.assertRegex(compact(self.main),
                         r"menuPreviewState.schedule = \{\}; "
                         r"menuPreviewState.last_menu_frame = \{\}; "
                         r"//[^\n]*? if \(g_app.capture.timelapse_creatures && "
                         r"!UsesRegionalWildlife\(\*gameSession\)\) "
                         r"DrawCreatureNameplates\(")

    def test_timelapse_day_drift_overrides_live_clock_by_frame_order(self):
        # Writer order: live clock, time-lapse drift, then scenario pins, so the drift beats the
        # live clock while a scenario's fixed time of day still beats the drift.
        main = self.main
        live = main.index("renderPipeline.set_time_of_day_hold(false);")
        # PinsTimeOfDay holds the policy; client_policy_test covers it.
        pin = "if (Luminumbra::TimelapseVista::PinsTimeOfDay("
        start = main.index(pin, live)
        self.assertEqual(compact(block(main[start:], pin)),
                         "renderPipeline.set_time_of_day(g_app.capture.timelapse_tod);")
        pins = main.index("scenario_runner->onPreRenderCapturePins();", live)
        self.assertLess(start, pins)

    def test_capture_day_phase_uses_calendar_without_frame_drift(self):
        update = block(read(CLIENT / "rendering/RenderPipeline.cpp"),
                       "void RenderPipeline::update_time_of_day(")
        advance = compact(block(update, "if (!m_timeOfDayHold && !m_todTickDriven)"))
        self.assertIn("m_dayLengthOverride ? m_dayLengthTicks : "
                      "m_renderClock.calendar().dayLengthTicks", advance)
        self.assertRegex(advance, r"if \(const auto& seconds = "
                         r"Client::presentation_clock\(\).capture_seconds\(\)\) "
                         r"m_elapsedDayPhase = std::fmod\(\*seconds / m_dayDurationSeconds, 1.0\); "
                         r"else m_elapsedDayPhase = std::fmod\(m_elapsedDayPhase \+ "
                         r"deltaTime / m_dayDurationSeconds, 1.0\);")
        self.assertIn("m_timeOfDay = Rendering::SolarTimeFromNoonElapsed("
                      "m_elapsedDayPhase, m_renderClock);", advance)
        self.assertIn("m_todTickDriven = false;", update)

    def test_disabled_timers_do_not_read_clocks(self):
        constructor = compact(block(self.header, "explicit StageTimer("))
        self.assertEqual(constructor, "if (m_running) m_start = std::chrono::steady_clock::now();")
        self.assertIn("m_running(enabled)", self.header)
        self.assertIn("time_point m_start{};", self.header)
        timer = block(self.header, "class StageTimer")
        self.assertEqual(timer.count("steady_clock::now()"), 2)
        self.assertTrue(compact(block(timer, "void stop()")).startswith("if (m_running) {"))
        scope = block(self.foliage, "class RebuildAttributionScope")
        self.assertIn("if (m_enabled) m_start = std::chrono::steady_clock::now();", compact(scope))
        self.assertTrue(compact(block(scope, "~RebuildAttributionScope()")).startswith(
            "if (!m_enabled) return;"))
        self.assertEqual(self.foliage.count("steady_clock::now()"), 2)
        self.assertNotRegex(self.foliage, r"Attribution::StageTimer\b")
        timers = re.findall(r"Attribution::FoliageStageTimer \w+\((.*?)\);", self.foliage, re.S)
        self.assertGreater(len(timers), 10)
        for arguments in timers:
            self.assertTrue(compact(arguments).startswith("m_rebuild_attribution, "))
            self.assertTrue(compact(arguments).endswith(", collect_attribution"))
        wrapper = compact(block(self.collector, "FoliageStageTimer::FoliageStageTimer("))
        self.assertEqual(wrapper, "")
        for guarded in ("m_stages_before(enabled ? rebuild.sum() : 0)",
                        "m_phases_before(enabled ? phase_total_ms() : 0)",
                        "m_timer(m_elapsed, enabled)"):
            self.assertIn(guarded, compact(self.collector))
        stop = compact(block(self.collector, "void FoliageStageTimer::stop()"))
        self.assertTrue(stop.startswith("if (!m_running) return; m_timer.stop();"))
        self.assertIn("m_ms += m_elapsed - (m_rebuild.sum() - m_stages_before) - "
                      "(phase_total_ms() - m_phases_before);", stop)
        self.assertTrue(stop.endswith("m_running = false;"))
        self.assertNotIn("steady_clock::now()", block(self.header, "class FoliageStageTimer"))

    def test_foliage_remainder_and_cpu_repacking_are_reported(self):
        rebuild = compact(block(self.foliage, "void FoliagePass::rebuild_instances("))
        self.assertIn("FoliageStageTimer repack_timer( m_rebuild_attribution, "
                      "m_rebuild_attribution.repack_ms, collect_attribution);", rebuild)
        self.assertIn("return total_ms - sum();", block(self.header, "struct FoliageRebuild"))
        self.assertIn("foliage_attribution.other(foliage_frame.rebuild_ms)", self.main)
        native = read(ROOT / "test/rendering/foliage_rebuild_test.cpp")
        counters = block(native, "TEST_F(FoliageRebuildTest, "
                         "CpuCountersDescribeInitialReusedAndCameraRebuilds)")
        self.assertIn("pass.rebuild_attribution()", counters)
        for field in ("admitted_columns", "reasons", "uploaded_bytes", "backlog", "path"):
            self.assertIn("work." + field, counters)
        self.assertIn("CheckWork(", counters)
        self.assertNotIn("_ms", counters)

    def test_water_subzones_share_the_opt_in_frame_and_csv(self):
        main = compact(self.main)
        self.assertIn("WaterAttribution::FrameScope water_scope(frame_attribution_enabled);", main)
        self.assertIn("foliage_frame.uploads, water_scope.snapshot())", main)
        self.assertRegex(main, r'const auto& water = water_scope.snapshot\(\); '
                              r'LUMINUMBRA_CORE_WARN\( " water-split:')
        for column in ("water_seed_inputs_ms", "water_initialization_ms", "water_sim_ms",
                       "water_seam_ms", "water_bookkeeping_ms", "water_fallback_columns"):
            self.assertIn(column, self.collector)

    def test_const_frame_scopes_allow_callback_collection(self):
        scope = block(self.header, "class FoliageFrameScope")
        self.assertIn("mutable FoliageFrame m_frame{};", scope)
        runtime = read(ROOT / "test/rendering/graphics_runtime_test.cpp")
        self.assertIn("const Attribution::FoliageFrameScope frame(true);", runtime)
        self.assertIn("return frame.snapshot().rebuild.reasons;", runtime)

    def test_both_frozen_entry_points_are_counted_once(self):
        rebuild = block(self.foliage, "void FoliagePass::rebuild_instances(")
        qualification = block(self.foliage, "bool FoliagePass::begin_qualification()")
        frozen = block(self.foliage, "void FoliagePass::rebuild_frozen_inputs()")
        for caller in (rebuild, qualification):
            self.assertEqual(caller.count("RebuildAttributionScope rebuild_scope(*this);"), 1)
            self.assertEqual(caller.count("rebuild_frozen_inputs();"), 1)
        self.assertNotIn("RebuildAttributionScope", frozen)
        self.assertNotIn("m_rebuild_attribution.dispatch_ms", rebuild)
        self.assertIn("m_rebuild_attribution = {};", qualification)
        self.assertIn("m_rebuild_attribution.reasons = Attribution::Initial;", qualification)
        self.assertIn("m_rebuild_attribution.path = Attribution::FoliagePath::FrozenGpu;", frozen)
        timer_position = frozen.index("Attribution::FoliageStageTimer timer(")
        for operation in ("m_blade_ssbo.clear()", "m_count_ssbo.clear()", "dispatch_scatter()", "submit_foliage_readback();"):
            self.assertGreater(frozen.index(operation), timer_position)
        self.assertNotIn("timer.stop()", frozen)

    def test_foliage_cached_uniforms_retain_attributed_program_lifetimes(self):
        init = block(self.foliage, "void FoliagePass::init_compute(")
        destroy = block(self.foliage, "void FoliagePass::destroy_compute()")
        upload = block(self.foliage, "bool FoliagePass::rebuild_instances_gpu(")
        dispatch = block(self.foliage, "bool FoliagePass::dispatch_scatter()")
        for program in ("m_compute_prog", "m_prefix_prog"):
            self.assertIn(f"Rhi::Program {program}{{}};", self.pass_header)
            self.assertIn(f"{program}.reset();", destroy)
            self.assertRegex(init, rf"Rhi::prepare_compute\(\s*{program}\.handle\(\)")
        for field in ("chunk_count", "archetype_count", "total_weight", "max_candidates",
                      "max_instances", "density_scale", "camera_xz", "fade_end_m", "wind_xz",
                      "emit", "group_count", "pass"):
            self.assertIn(f'"u_{field}"', init)
        self.assertNotIn("glGetUniformLocation(", upload + dispatch)
        self.assertNotIn(".parameter_location(", upload + dispatch)
        self.assertEqual(dispatch.count("m_compute_prog.handle()"), 2)
        self.assertEqual(dispatch.count("m_prefix_prog.handle()"), 1)
        self.assertEqual(dispatch.count("encoder.dispatch("), 3)
        self.assertNotRegex(dispatch, r"\bgl(?:UseProgram|DispatchCompute)\s*\(")
        program = read(CLIENT / "rendering/rhi/gl/Program.cpp")
        prepare = block(program, "bool prepare_compute(")
        self.assertIn("linked->getUniformLocation(slot.name)", prepare)
        self.assertIn("linked->compute = std::move(bindings)", prepare)
        backend = block(read(CLIENT / "rendering/rhi/gl/Compute.cpp"), "bool Gl::dispatch(")
        self.assertIn("bind_program(cmd.program, cmd.preserve_for_replay)", backend)
        self.assertIn("AttributedGl::UseProgram(glUseProgram, 0)", backend)
        self.assertNotIn("glGetUniformLocation(", backend)
        self.assertIn("m_uploaded_input_hash.reset();", destroy)
        self.assertIn("m_uploaded_chunk_count = 0;", destroy)
        self.assertIn("m_group_storage_bytes = 0;", destroy)

    def test_client_uses_only_the_opt_in_profiler_interface(self):
        targets = read(ROOT / "src/CMakeLists.txt")
        links = re.search(r"target_link_libraries\(luminumbra_client_engine\s+(.*?)\)", targets, re.S)
        self.assertIsNotNone(links)
        self.assertIn("luminumbra_profiler", links.group(1))
        self.assertNotIn("TracyClient", links.group(1))
        tracy = read(ROOT / "cmake/tracy.cmake")
        self.assertRegex(tracy, r'option\(LUMINUMBRA_ENABLE_TRACY\s+"[^"\n]*" OFF\)')
        before, gated = tracy.split("if(LUMINUMBRA_ENABLE_TRACY)", 1)
        enabled = gated.split("else()", 1)[0]
        self.assertIn("FetchContent_MakeAvailable(tracy)", enabled)
        self.assertIn("target_link_libraries(luminumbra_profiler INTERFACE TracyClient)", enabled)
        self.assertNotIn("FetchContent", before.split("option(", 1)[1])

    def test_public_counts_use_readback_values_and_publish_unknown(self):
        for accessor, result in (("bool frame_instance_count_known()", ".has_value()"),
                                 ("std::size_t frame_instance_count()", ".value_or(0)")):
            body = compact(block(self.pass_header, accessor))
            self.assertIn("generated_instance_count( m_gpu_active, m_readback_enabled, "
                          "m_gpu_generated_count.has_value(), m_gpu_active ? "
                          "m_gpu_generated_count.value_or(0) : m_draw_instance_limit)", body)
            self.assertTrue(body.endswith(result + ";"))
        readback = block(self.foliage, "void FoliagePass::poll_foliage_readback()")
        self.assertIn("m_gpu_generated_count = count;", readback)
        self.assertIn("m_gpu_count_generation = generation;", readback)
        gpu = block(self.foliage, "bool FoliagePass::rebuild_instances_gpu(")
        self.assertIn("m_gpu_generated_count.reset();", gpu)
        scan = compact(read(CLIENT / "rendering/FrameScan.cpp"))
        self.assertIn("fol->frame_instance_count_known()", scan)
        self.assertIn('foliage["instances"] = report.foliage_instance_count_known ? '
                      'nlohmann::json(report.foliage_instances) : nlohmann::json(nullptr);', scan)
        pipeline = compact(block(read(CLIENT / "rendering/RenderPipeline.cpp"),
                                 "void RenderPipeline::execute_stage_foliage("))
        self.assertIn("!m_foliage_pass->frame_instance_count_known() && "
                      "m_foliage_pass->last_draw_calls() > 0", pipeline)
        self.assertIn("m_last_render_pass_stats.foliage_instance_count_known = "
                      "m_foliage_pass->frame_instance_count_known();", pipeline)
        overlay = compact(block(read(CLIENT / "app/DebugOverlays.cpp"),
                                "void DrawGpuProfilerContents("))
        self.assertNotIn("ImGui::Begin(", overlay)
        self.assertNotIn("ImGui::End(", overlay)
        self.assertIn('if (gp.foliage_instance_count_known) ImGui::Text(', overlay)
        self.assertIn('capacity (count unavailable)', overlay)
        main = compact(self.main)
        self.assertIn("foliage_frame.capacity, foliage_frame.count_known, "
                      "foliage_frame.generated_count, foliage_frame.count_generation, phase_scope.snapshot(), foliage_frame.uploads, water_scope.snapshot())", main)
        scope = compact(block(self.foliage, "~RebuildAttributionScope()"))
        self.assertIn("m_pass.frame_instance_count_known() ? "
                      "std::optional<std::size_t>(m_pass.frame_instance_count()) : std::nullopt", scope)

    def test_menu_phase_collection_removes_nested_work_from_parent_buckets(self):
        main = compact(self.main)
        self.assertIn("PhaseFrameScope phase_scope(frame_attribution_enabled);", main)
        for parent in ("menu", "render", "poll", "ui"):
            self.assertIn(f"const double {parent}_phases_before = Attribution::phase_total_ms();", main)
            self.assertIn(f"Attribution::phase_total_ms() - {parent}_phases_before", main)
        self.assertIn("buckets.other(_wallMs, phase_scope.snapshot())", main)
        self.assertIn("buckets.other(frame_ms, phases)", compact(self.collector))
        self.assertIn("count_generation, phases, uploads, water)",
                      compact(block(self.collector, "bool FrameRecorder::record(")))
        self.assertIn("Phase::WorldCreateCallback", block(self.main, "auto start_world_creation ="))
        self.assertIn("Phase::WorldLoadCallback", block(self.main, "auto start_world_load ="))
        ui = read(CLIENT / "ui/Rml_UIManager.cpp")
        for method, phase in (("Update()", "UiUpdate"), ("Render()", "UiRender"),
                              ("LoadDocument(", "DocumentLoad")):
            self.assertIn(f"Phase::{phase}", block(ui, f"void RmlUiManager::{method}"))
        backend = read(CLIENT / "ui/gl3/RmlUi_Renderer_GL3.cpp")
        for marker in ("RenderInterface_GL3::LoadTexture(", "RenderInterface_GL3::GenerateTexture("):
            self.assertIn("Phase::TextureLoad", block(backend, marker))
        preview = read(CLIENT / "world/WorldgenPreview.cpp")
        self.assertIn("Phase::PreviewAdoption", block(preview, "void WorldgenPreview::swap_pending_into_live("))
        for marker in ("bool WorldgenPreview::render(", "bool WorldgenPreview::render_to_backbuffer("):
            self.assertIn("Phase::MenuScene", block(preview, marker))
        self.assertIn("Phase::UiFilters", block(backend, "bool RenderInterface_GL3::RenderFilters("))
        programs = read(CLIENT / "rendering/rhi/gl/UiPrograms.cpp")
        self.assertIn("Phase::ShaderLoad", block(programs, "bool Programs::Data::create("))
        self.assertIn("programs.select(", block(backend, "void RenderInterface_GL3::UseProgram("))
        self.assertIn("program.use();", block(programs, "ProgramHandle Programs::select("))
        self.assertIn("Phase::ShaderLoad",
                      block(read(CLIENT / "rendering/rhi/gl/AtlasBake.cpp"),
                            "AttributedGl::Program CompileBakeProgram("))
        # Every raw compute compile goes through one cached factory that owns the phase scope.
        compute_factory = block(read(CLIENT / "rendering/rhi/gl/Program.cpp"),
                                "ComputeProgramResult CreateCachedComputeProgram(")
        self.assertIn("Phase::ShaderLoad", compute_factory)
        for path, marker in (("rendering/rhi/gl/Atmosphere.cpp", "Program compile_compute("),
                             ("rendering/passes/LuminanceMeterPass.cpp", "Rhi::Program create_compute_program("),
                             ("rendering/passes/FoliagePass.cpp", "Rhi::Program compile_compute_program(")):
            wrapper = block(read(CLIENT / path), marker)
            self.assertIn("CreateCachedComputeProgram(", wrapper)
            self.assertNotIn("glCreateShader(", wrapper)
            self.assertNotIn("glCompileShader(", wrapper)
        self.assertIn("canvas.draw(", block(backend, "void RenderInterface_GL3::RenderGeometry("))
        canvas = read(CLIENT / "rendering/rhi/gl/Ui.cpp")
        self.assertIn("current_device().graphics().draw_ui(", block(canvas, "void Canvas::draw("))
        device = read(CLIENT / "rendering/rhi/gl/GraphicsDevice.cpp")
        self.assertRegex(block(device, "bool draw_ui("), r"AttributedGl::Submit\(\s*glDrawElements,")
        shader = read(CLIENT / "rendering/Shader.cpp")
        self.assertIn("Phase::ShaderLoad", block(shader, "Shader::buildProgram("))
        self.assertIn("m_program.use();", block(shader, "void Shader::use()"))
        backend = read(CLIENT / "rendering/rhi/gl/Program.cpp")
        self.assertIn("bind_program(m_handle);", block(backend, "void Program::use()"))
        bind = block(backend, "void bind_program(")
        self.assertIn("bind_program(m_handle, true);", block(backend, "void Program::use_for_replay()"))
        self.assertIn("linked->graphics || preserve_for_replay", bind)
        self.assertIn("PreserveReplayObject(ReplayObjectKind::Program, linked->native)", bind)
        self.assertIn("AttributedGl::UseProgram(glUseProgram, linked->native)", bind)

    def test_mutable_header_state_uses_function_local_storage(self):
        for path, signature, storage in (
                ("app/FrameAttribution.h", "inline bool& shader_first_use_collection_enabled()",
                 "static constinit bool enabled = false; return enabled;"),
                ("rendering/FarWorldReplay.h", "inline ReplayStateAccess*& active_replay_state()",
                 "static thread_local ReplayStateAccess* state = nullptr; return state;")):
            with self.subTest(path=path):
                self.assertEqual(compact(block(read(CLIENT / path), signature)), storage)

    def test_program_accessor_has_constant_initialized_storage_without_a_local_guard(self):
        gl = read(CLIENT / "rendering/AttributedGl.h")
        self.assertEqual(compact(block(gl, "inline Client::Attribution::ProgramFirstUse& programs()")),
                         "return detail::program_storage.state;")
        self.assertIn("inline constinit const ProgramStorage program_storage{};", gl)
        self.assertEqual(compact(block(gl, "struct ProgramStorage")),
                         "mutable Client::Attribution::ProgramFirstUse state;")
        helper = read(CLIENT / "app/ProgramFirstUse.h")
        self.assertIn("constexpr ProgramFirstUse() = default;", helper)
        self.assertIn("std::optional<std::unordered_map<std::uint32_t, State>> m_programs;", helper)

    def test_all_program_lifetimes_and_submissions_use_first_use_attribution(self):
        # Enumerate the rendering and both UI backends, including state restores,
        # platform branches, compute kernels, indirect and instanced submissions.
        call = re.compile(r"\bgl(?:CreateProgram|DeleteProgram|UseProgram|"
                          r"Draw(?:Arrays|Elements)\w*|MultiDraw\w*|DispatchCompute\w*)\s*\(")
        count = 0
        for tree in (CLIENT / "rendering", CLIENT / "ui"):
            for path in sorted(tree.rglob("*")):
                if path.suffix not in (".cpp", ".h", ".ipp"):
                    continue
                source = read(path)
                code = re.sub(
                    r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
                    " ", source, flags=re.S)
                self.assertIsNone(call.search(code), str(path.relative_to(ROOT)))
                count += code.count("AttributedGl::Submit(")
        self.assertGreater(count, 40)
        helper = read(CLIENT / "app/ProgramFirstUse.h")
        submit = compact(block(helper, "void submit("))
        self.assertTrue(submit.startswith("if (m_bound->pending) {"))
        self.assertNotIn("PhaseScope", submit)
        self.assertNotIn("lookup(", submit)
        self.assertLess(submit.index("m_bound->pending = false;"),
                        submit.index("if (shader_first_use_collection_enabled())"))
        for method, invocation in (("use_attributed(", "function(program);"),
                                   ("submit_attributed(", "function(std::forward<Args>(args)...);")):
            cold = compact(block(helper, "void " + method))
            self.assertLess(cold.index("++m_attributed_calls;"), cold.index("const PhaseScope"))
            self.assertLess(cold.index("const PhaseScope phase(Phase::ShaderFirstUse);"),
                            cold.index(invocation))
            self.assertIn("LUMINUMBRA_FIRST_USE_COLD void " + method, helper)
            self.assertNotIn("phase.stop", cold)
        use = compact(block(helper, "void use("))
        self.assertIn("if (static_cast<unsigned>(shader_first_use_collection_enabled()) & "
                      "static_cast<unsigned>(m_bound->pending))", use)
        self.assertNotIn("PhaseScope", use)
        self.assertNotIn("lookup(", use)
        self.assertEqual(compact(block(helper, "void bind(const Program&")),
                         "m_bound = program.state;")
        self.assertIn("__declspec(noinline)", helper)
        self.assertIn("__attribute__((cold, noinline))", helper)
        gl = read(CLIENT / "rendering/AttributedGl.h")
        self.assertIn("return programs().created(function());", block(gl, "CreateProgram("))
        self.assertIn("programs().deleted(program);", block(gl, "DeleteProgram("))
        self.assertIn("programs().use(function, program);", block(gl, "UseProgram("))
        self.assertIn("programs().submit(function, std::forward<Args>(args)...);",
                      block(gl, "Submit("))
        self.assertNotIn("thread_local", gl)
        self.assertNotIn("PhaseScope", gl)
        self.assertEqual(compact(block(self.header, "inline bool& shader_first_use_collection_enabled()")),
                         "static constinit bool enabled = false; return enabled;")
        for method in ("PhaseFrameScope::PhaseFrameScope(", "PhaseFrameScope::~PhaseFrameScope()"):
            self.assertIn("shader_first_use_collection_enabled() = current_phases() != nullptr;",
                          block(self.collector, method))
        preview = read(ROOT / "tools/static_preview/CMakeLists.txt")
        self.assertIn('"${STATIC_PREVIEW_ROOT}/src/luminumbra_client/app/FrameAttribution.cpp"',
                      preview)

    def test_static_preview_compiles_the_diagnostic_id_codec_its_units_call(self):
        # The standalone preview DLL links no client library, so every unit it compiles that
        # submits diagnostic draws (DiagnosticDrawTable::submit -> EncodeDiagnosticId) needs the
        # codec unit in the same target; otherwise MSVC/MSYS2 fail to link the DLL.
        preview = read(ROOT / "tools/static_preview/CMakeLists.txt")
        target = re.search(r"add_library\(luminumbra_render_static SHARED(.*?)\)", preview, re.S)
        self.assertIsNotNone(target)
        sources = re.findall(r'"\$\{STATIC_PREVIEW_ROOT\}/(src/[^"]+\.cpp)"', target.group(1))
        callers = [source for source in sources
                   if re.search(r'#include "(?:rendering/|\.\./\.\./)?DiagnosticDrawTable\.h"|EncodeDiagnosticId\(',
                                read(ROOT / source))]
        self.assertIn("src/luminumbra_client/rendering/rhi/gl/DiagnosticTargets.cpp", callers)
        self.assertIn("src/luminumbra_client/rendering/rhi/gl/DiagnosticStorage.cpp", sources)
        self.assertIn("src/luminumbra_client/rendering/DiagnosticCapture.cpp", sources)

    def test_program_owners_retain_the_first_use_bit_on_every_backend(self):
        for path, members in (
            ("rendering/Shader.h", ("m_program",)),
            ("rendering/passes/HizPyramidPass.h", ("m_program",)),
            ("rendering/passes/InstanceCullPass.h", ("m_program",)),
            ("rendering/passes/FoliagePass.h", ("m_compute_prog", "m_prefix_prog")),
            ("rendering/passes/FroxelPass.h", ("m_inject_program", "m_integrate_program")),
            ("rendering/passes/LuminanceMeterPass.h", ("m_reduce_program",)),
        ):
            source = read(CLIENT / path)
            for member in members:
                self.assertIn(f"Rhi::Program {member}{{}};", source, path)
        storage = block(read(CLIENT / "rendering/rhi/gl/Program.cpp"), "struct LinkedProgram")
        self.assertIn("AttributedGl::Program native{};", storage)
        self.assertIn("AttributedGl::DeleteProgram(glDeleteProgram, native)", storage)
        programs = read(CLIENT / "rendering/rhi/gl/UiPrograms.cpp")
        self.assertIn("EnumArray<Program, ProgramId>", programs)
        atmosphere = read(CLIENT / "rendering/rhi/Atmosphere.h")
        for member in ("m_skyview_compute_prog", "m_transmittance_compute_prog",
                       "m_multiscatter_compute_prog"):
            self.assertIn(f"Program {member}{{}};", atmosphere)
        backend = read(CLIENT / "rendering/rhi/gl/Atmosphere.cpp")
        self.assertIn("dispatch_lut(const Program& program", backend)
        dispatch = block(backend, "bool dispatch_lut(")
        self.assertIn("ComputeDispatch command{.program = program.handle()", dispatch)
        self.assertIn("Gl::dispatch(command)", dispatch)
        self.assertIn("m_atmosphere.prewarm(kAtmosphereKernels)",
                      block(read(CLIENT / "rendering/SkyAtmosphereLut.ipp"),
                            "void SkyAtmosphereLut::prewarm_gpu_compute("))
        # Helpers must not erase the retained bit by converting creation to GLuint.
        for path in CLIENT.rglob("*"):
            if path.suffix in (".cpp", ".h", ".ipp"):
                self.assertNotRegex(read(path),
                                    r"\b(?:GLuint|u32|std::uint32_t)\s+\w+\s*=\s*"
                                    r"(?:Luminumbra::Rendering::)?AttributedGl::CreateProgram\(",
                                    str(path.relative_to(ROOT)))

    def test_nested_phase_scopes_exclude_children_and_foliage(self):
        constructor = compact(block(self.collector, "PhaseScope::PhaseScope("))
        self.assertTrue(constructor.startswith("if (!enabled || !current_phases()) return;"))
        destructor = compact(block(self.collector, "PhaseScope::~PhaseScope()"))
        self.assertTrue(destructor.startswith("if (!m_totals) return;"))
        self.assertIn("m_totals->add(m_phase, elapsed, m_children_ms, foliage - m_child_foliage_ms)",
                      destructor)
        self.assertIn("m_parent->m_children_ms += elapsed;", destructor)
        self.assertIn("m_parent->m_child_foliage_ms += foliage;", destructor)
        rebuild = block(self.foliage, "~RebuildAttributionScope()")
        self.assertIn("Attribution::phase_total_ms() - m_phases_before", rebuild)

    def test_collectors_borrow_mutable_storage_through_thread_local_accessors(self):
        # Check the live accessors and every consumer, so an unused TLS helper
        # cannot hide a process-global pointer or a stale restoration path.
        for signature, declaration, result in (
            ("FoliageFrame*& current_foliage_frame()",
             "thread_local FoliageFrame* frame = nullptr;", "frame"),
            ("PhaseTotals*& current_phases()",
             "thread_local PhaseTotals* totals = nullptr;", "totals"),
            ("const PhaseScope*& current_phase_scope()",
             "thread_local const PhaseScope* scope = nullptr;", "scope"),
        ):
            self.assertIn(signature, self.collector)
            self.assertEqual(compact(block(self.collector, signature)),
                             f"{declaration} return {result};")
        self.assertEqual(len(re.findall(r"\bthread_local\b", self.collector)), 3)
        self.assertNotRegex(self.collector,
                            r"\b(?:current_phases|current_phase_scope)\b(?!\s*\()")
        for owner, storage in (("FoliageFrameScope", "FoliageFrame m_frame{};"),
                               ("PhaseFrameScope", "PhaseTotals m_totals{};")):
            self.assertIn("mutable " + storage, block(self.header, "class " + owner))
        self.assertNotIn("const_cast", self.collector + self.header)
        for marker, fragments in (
            ("PhaseFrameScope::PhaseFrameScope(",
             ("current_phases() = enabled ? &m_totals : nullptr;",)),
            ("PhaseFrameScope::~PhaseFrameScope()",
             ("current_phases() = m_previous;",)),
            ("bool PhaseFrameScope::is_current() const",
             ("return current_phases() == &m_totals;",)),
            ("double phase_total_ms()",
             ("const auto* totals = current_phases();", "return totals ? totals->sum() : 0;")),
            ("PhaseScope::PhaseScope(",
             ("m_totals = current_phases();", "m_parent = current_phase_scope();",
              "current_phase_scope() = this;")),
            ("PhaseScope::~PhaseScope()",
             ("m_parent->m_totals == m_totals", "current_phase_scope() = m_parent;")),
            ("bool PhaseScope::is_current() const",
             ("m_totals == current_phases() && current_phase_scope() == this",)),
        ):
            body = compact(block(self.collector, marker))
            for fragment in fragments:
                self.assertIn(fragment, body)
        self.assertIn(": m_previous(current_phases())", self.collector)

    def test_menu_cache_captures_before_ui_and_bypasses_render_on_reuse(self):
        menu = block(read(CLIENT / "app/MenuScreens.cpp"), "void RenderMenuScreens(")
        self.assertLess(menu.index("copy_scene_image(true)"), menu.index("uiManager->Render()"))
        self.assertLess(menu.index("copy_scene_image(false)"), menu.index("uiManager->Render()"))
        refresh = block(menu, "if (drawable && (refresh || !has_image))")
        self.assertIn("render_to_backbuffer(renderPipeline, render_delta)", refresh)
        self.assertIn("renderPipeline.render_frame(", refresh)
        self.assertIn("schedule.rendered()", refresh)
        reuse = block(menu, "else if (previewState.schedule.valid())")
        self.assertEqual(compact(reuse), "previewState.scene_image.copy_scene_image(false);")
        self.assertIn("document_generation()", menu)
        self.assertIn("worldgenPreview->rebuild_generation()", menu)
        self.assertIn(".renderer_target = renderPipeline.resize_generation()", compact(menu))
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        setter = block(pipeline, "void RenderPipeline::set_render_scale(")
        self.assertIn("resize_graphics_targets(scale, m_shadow_pass->shadow_map().resolution)", setter)
        resize = block(pipeline, "bool RenderPipeline::resize_graphics_targets(")
        self.assertIn("return ApplySceneRenderScale(", resize)
        self.assertLess(resize.index("if (!m_render_registry.replace_targets("),
                        resize.index("++m_resize_generation;"))
        for method in ("void RenderPipeline::on_resize(", "bool RenderPipeline::resize_graphics_targets("):
            self.assertIn("++m_resize_generation;", block(pipeline, method))
        for getter in ("render_scale", "get_exposure_override", "get_cloud_quality",
                       "get_ssao_quality", "volumetric_quality", "taau_enabled",
                       "sky_lut_gpu_enabled", "auto_exposure_metered", "graphics_runtime_config"):
            self.assertIn(f"renderPipeline.{getter}()", menu)
        self.assertLess(menu.index("camera_revision.observe(camera_state())"),
                        menu.index("camera->Yaw = 95.0f"))
        self.assertGreater(menu.index("camera_revision.animated(camera_state())"),
                           menu.index("camera->updateCameraVectors()"))
        self.assertIn("schedule.update(now, key, interactive)", menu)
        self.assertIn("menu_backdrop_yaw += menu_delta", menu)
        self.assertIn("worldgenPreview->tick(menu_delta)", menu)
        self.assertIn("menuPreviewState.schedule = {};", self.main)
        self.assertIn("menuPreviewState.scene_image.release_scene_image();",
                      block(self.main, "factory.release_menu ="))
        startup = read(CLIENT / "rendering/rhi/Startup.cpp")
        shutdown = block(startup, "void Startup::teardown_client(")
        self.assertLess(shutdown.index("m_factory.release_menu();"),
                        shutdown.index("m_factory.destroy_window();"))

    def test_capture_samples_require_success_and_refusals_replay_without_progress(self):
        menu = block(read(CLIENT / "app/MenuScreens.cpp"), "void RenderMenuScreens(")
        scene = block(menu, "if (scenic || previewActive)")
        refresh = block(scene, "if (drawable && (refresh || !has_image))")
        self.assertIn("bool scene_rendered = false;", menu[:menu.index("if (scenic || previewActive)")])
        self.assertEqual(menu.count("scene_rendered = true;"), 1)
        self.assertEqual(menu.count("schedule.rendered();"), 1)
        self.assertIn("bool rendered = false;", refresh)
        preview = compact(block(refresh, "if (previewActive)"))
        self.assertEqual(preview,
                         "if (uiManager && worldgenPreview) DrawCharacterPreview(app, window, "
                         "render_delta, renderPipeline, *uiManager, *worldgenPreview); rendered = "
                         "worldgenPreview->render_to_backbuffer(renderPipeline, render_delta);")
        # A replayed frame leaves the figure alone, and so does a refused one: the diorama refuses
        # only without a world, and then the figure returns before it moves or draws.
        source = read(CLIENT / "app/MenuScreens.cpp")
        self.assertEqual(source.count("DrawCharacterPreview("), 2)
        figure = compact(block(source, "void DrawCharacterPreview("))
        self.assertIn("auto* world = diorama.figure_world(); if (!state.active || !world) {", figure)
        self.assertLess(figure.index("!world"), figure.index("figure.Advance(delta);"))
        self.assertLess(figure.index("!world"), figure.index("figure.Draw("))
        # Only the diorama's frame moves the sky and the weather.
        draw = compact(read(CLIENT / "game/CharacterPreviewDraw.cpp"))
        self.assertEqual(draw.count("pipeline.render_frame("), 1)
        self.assertIn("pipeline.render_frame(m_scene, world, camera, 0.0f, false);", draw)
        scenic = compact(block(refresh, "else"))
        self.assertTrue(scenic.endswith("rendered = true;"))
        self.assertLess(scenic.index("renderPipeline.render_frame("), scenic.index("rendered = true;"))
        success = compact(block(refresh, "if (rendered)"))
        self.assertTrue(success.startswith("scene_rendered = true;"))
        self.assertIn("previewState.schedule.rendered();", success)
        refused = compact(block(refresh, "else if (has_image && previewState.schedule.valid())"))
        self.assertEqual(refused, "previewState.scene_image.copy_scene_image(false);")
        self.assertLess(menu.index("uiManager->Render();"), menu.index("bool ready_to_capture = false;"))

    def test_capture_settling_evaluates_live_throttle_and_admission_predicates(self):
        # Evaluate the shipping scheduler and counter guards, not a separately
        # hardcoded cadence. Binding checks above keep render success outside replay.
        menu = block(read(CLIENT / "app/MenuScreens.cpp"), "void RenderMenuScreens(")
        regular = block(menu, "else if (app.capture.ui_screenshot_settle < 30)")
        regular = re.sub(r"//[^\n]*", "", regular)
        admission = re.fullmatch(r"\s*if \((.*?)\)\s*"
                                r"\+\+app.capture.ui_screenshot_settle;\s*", regular, re.S)
        self.assertIsNotNone(admission)
        predicate = admission.group(1)
        for scenic, preview, rendered in ((False, False, False), (True, False, False),
                                         (False, True, False), (True, False, True),
                                         (False, True, True)):
            self.assertEqual(cpp_expression(predicate, scene_rendered=rendered,
                                            scenic=scenic, previewActive=preview),
                             rendered or not (scenic or preview))
        schedule = read(CLIENT / "app/MenuSceneSchedule.h")
        update = block(schedule, "bool update(")
        render_delta = re.sub(r"//[^\n]*", "", block(schedule, "float render_delta_seconds() const"))
        self.assertEqual(compact(render_delta),
                         "return std::min(std::chrono::duration<float>(m_now - m_last_render).count(), 1.0f / 20.0f);")
        self.assertIn("m_last_render = m_now;", block(schedule, "void rendered()"))
        self.assertIn("m_now = now;", update)
        slot_expression = re.search(r"const auto slot = (.*?);", update, re.S).group(1)
        refresh_expression = re.search(r"return (.*?);", update, re.S).group(1)
        second = int(re.search(r"kSecond = ([\d']+);", schedule).group(1).replace("'", ""))
        last_slot, valid, samples, replayed = -1, False, 0, 0
        for tick in range(1001):  # 1000 Hz UI over exactly one elapsed second
            slot = cpp_expression(slot_expression, elapsed=tick * 1_000_000, kSecond=second)
            refresh = cpp_expression(refresh_expression, **{
                "key.width": 1920, "key.height": 1080, "m_valid": valid,
                "due": slot != last_slot, "interactive": False})
            last_slot = slot
            if refresh:
                valid = True
            else:
                replayed += 1
            samples += bool(cpp_expression(predicate, scene_rendered=refresh,
                                           scenic=True, previewActive=False))
            if tick == 30:
                self.assertEqual(samples, 1)  # 31 UI frames cannot settle a scene
            if tick == 966:
                self.assertEqual(samples, 29)
        self.assertEqual((samples, replayed), (31, 970))
        for width, height, interactive, expected in ((0, 1080, True, False),
                                                      (1920, 0, True, False),
                                                      (1920, 1080, True, True),
                                                      (1920, 1080, False, False)):
            self.assertEqual(cpp_expression(refresh_expression, **{
                "key.width": width, "key.height": height, "m_valid": True,
                "due": False, "interactive": interactive}), expected)

    def test_render_delta_matches_shipping_ceiling_and_preserves_elapsed_consumers(self):
        schedule = read(CLIENT / "app/MenuSceneSchedule.h")
        body = re.sub(r"//[^\n]*", "", block(schedule, "float render_delta_seconds() const"))
        bounded = re.fullmatch(
            r"\s*return std::min\(std::chrono::duration<float>\(m_now - m_last_render\)"
            r"\.count\(\), ([\d.]+)f / ([\d.]+)f\);\s*", body)
        self.assertIsNotNone(bounded)
        numerator, denominator = map(float, bounded.groups())
        ceiling = numerator / denominator
        shipping = re.search(
            r"deltaTime = benchmark_v4 \? ([\d.]+)f / ([\d.]+)f : "
            r"std::min\(deltaTime, ([\d.]+)f / ([\d.]+)f\);", self.main)
        self.assertIsNotNone(shipping)
        capture_delta = float(shipping[1]) / float(shipping[2])
        self.assertEqual(capture_delta, 1.0 / 30.0)
        self.assertEqual(ceiling, float(shipping[3]) / float(shipping[4]))
        self.assertEqual(ceiling, 0.05)
        # Evaluate the scalar operation extracted above, without native execution.
        for elapsed, expected in ((0, 0), (0.001, 0.001), (0.033, 0.033),
                                  (0.049, 0.049), (0.05, 0.05), (0.051, 0.05),
                                  (0.730, 0.05), (60, 0.05), (99.9, 0.05),
                                  (-0.001, -0.001)):
            with self.subTest(elapsed=elapsed):
                self.assertEqual(min(elapsed, ceiling), expected)
        self.assertEqual(compact(block(schedule, "double elapsed_seconds() const")),
                         "return std::chrono::duration<double>(m_now - m_epoch).count();")
        self.assertEqual(compact(block(schedule, "void invalidate()")), "m_valid = false;")
        self.assertEqual(compact(block(schedule, "void rendered()")),
                         "m_valid = true; m_last_render = m_now;")
        update = block(schedule, "bool update(")
        self.assertEqual(compact(block(update, "if (!m_started)")),
                         "m_started = true; m_epoch = now; m_last_render = now;")
        self.assertEqual(update.count("m_last_render ="), 1)
        self.assertEqual(update.count("m_epoch ="), 1)
        menu = block(read(CLIENT / "app/MenuScreens.cpp"), "void RenderMenuScreens(")
        self.assertIn("std::chrono::duration<float>(menu_now - previewState.last_menu_frame).count()", menu)
        self.assertIn("app.menu.menu_backdrop_yaw += menu_delta;", menu)
        self.assertIn("worldgenPreview->tick(menu_delta);", menu)
        self.assertIn("std::chrono::steady_clock::now()", menu)
        refresh = block(menu, "if (drawable && (refresh || !has_image))")
        self.assertIn("const float render_delta = previewState.schedule.render_delta_seconds();", refresh)
        self.assertIn("worldgenPreview->render_to_backbuffer(renderPipeline, render_delta)", refresh)
        self.assertIn("*camera, render_delta,", compact(refresh))
        preview = block(read(CLIENT / "world/WorldgenPreview.cpp"), "bool WorldgenPreview::render_to_backbuffer(")
        self.assertIn("pipeline.render_frame(m_registry, *m_world, cam, dt,", preview)
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        prepare = block(pipeline, "void RenderPipeline::prepare_frame(")
        self.assertIn("m_particle_pass->update(deltaTime);", prepare)
        self.assertIn("m_frame_prepared.delta_time = deltaTime;", prepare)
        self.assertIn("RenderMenuScreens(g_app, window, deltaTime,", compact(self.main))
        self.assertLess(shipping.start(), self.main.index("RenderMenuScreens(g_app,"))
        thumbnails = block(menu, "if (app.capture.ui_thumbs > 0")
        self.assertIn("*camera, deltaTime,", compact(thumbnails))

    def test_preview_capture_requires_ready_successes_and_keeps_the_timeout(self):
        menu = block(read(CLIENT / "app/MenuScreens.cpp"), "void RenderMenuScreens(")
        preview = block(menu, "if (preview_live_screen)")
        readiness = preview[preview.index("const bool world_ready"):]
        reset = re.search(r"if \((.*?)\)\s*app.capture.ui_preview_settle_after_ready = 0;",
                          readiness, re.S).group(1)
        increment = re.search(r"else if \((.*?)\)\s*\+\+app.capture.ui_preview_settle_after_ready;",
                              readiness, re.S).group(1)
        settled = re.search(r"const bool settled = (.*?);", readiness, re.S).group(1)
        timeout = re.search(r"const bool timed_out = (.*?);", readiness, re.S).group(1)
        self.assertRegex(compact(readiness), r"kPreviewTimeoutSeconds = 45\.0;")
        self.assertRegex(compact(readiness), r"kPreviewSettleAfterReady = 40;")
        self.assertIn("ready_to_capture = settled || timed_out;", readiness)
        self.assertIn("worldgenPreview && worldgenPreview->world_ready()", preview)
        armed = block(preview, "if (!s_preview_wait_armed)")
        self.assertIn("app.capture.ui_preview_settle_after_ready = 0;", armed)
        self.assertIn("s_preview_wait_start = std::chrono::steady_clock::now();", armed)
        self.assertEqual(menu.count("s_preview_wait_start = std::chrono::steady_clock::now();"), 1)
        count = 0
        # Pending/missing world, successful renders, cache replays, refused renders,
        # readiness loss, inactive preview, then a fresh uninterrupted warmup.
        for ready, active, rendered, expected in (
                [(False, True, False, 0)] + [(True, True, True, n) for n in range(1, 40)] +
                [(True, True, False, 39), (False, True, False, 0),
                 (True, True, True, 1), (True, False, False, 0)] +
                [(True, True, True, n) for n in range(1, 41)]):
            values = dict(world_ready=ready, previewActive=active, scene_rendered=rendered)
            if cpp_expression(reset, **values):
                count = 0
            elif cpp_expression(increment, **values):
                count += 1
            self.assertEqual(count, expected)
            self.assertEqual(cpp_expression(settled, **{
                "world_ready": ready, "app.capture.ui_preview_settle_after_ready": count,
                "kPreviewSettleAfterReady": 40}), ready and count >= 40)
        for waited, expected in ((0, False), (44.999, False), (45, True), (46, True)):
            self.assertEqual(cpp_expression(timeout, waited_s=waited,
                                            kPreviewTimeoutSeconds=45.0), expected)

    def test_capture_invalidation_batch_advancement_and_thumbnail_siblings(self):
        menu = block(read(CLIENT / "app/MenuScreens.cpp"), "void RenderMenuScreens(")
        transition = block(menu, "if (!previewState.capture_key || key != *previewState.capture_key)")
        for reset in ("app.capture.ui_screenshot_settle = 0;",
                      "app.capture.ui_preview_settle_after_ready = 0;",
                      "previewState.capture_key = key;"):
            self.assertIn(reset, transition)
        self.assertLess(menu.index("previewState.capture_key = key;"),
                        menu.index("schedule.update(now, key, interactive)"))
        self.assertIn("std::optional<MenuSceneKey> capture_key;", read(CLIENT / "app/MenuScreens.h"))
        without_scene = block(menu[menu.index("} else if (previewState.schedule.valid())"):], "else {")
        reset = block(without_scene, "if (previewState.capture_key)")
        for fragment in ("app.capture.ui_screenshot_settle = 0;",
                         "app.capture.ui_preview_settle_after_ready = 0;",
                         "previewState.capture_key.reset();"):
            self.assertIn(fragment, reset)
        # The inner ready log has no capture writes; use the final ready block.
        capture = block(menu[menu.index("} else if (app.capture.ui_screenshot_settle < 30)"):],
                        "if (ready_to_capture)")
        self.assertIn("s_preview_wait_armed = false;", capture)
        self.assertLess(capture.index("WriteUiScreenshot("), capture.index("++app.capture.ui_screen_index;"))
        for fragment in ("app.capture.ui_screenshot_settle = 0;",
                         "app.capture.ui_preview_settle_after_ready = 0;",
                         "previewState.capture_key.reset();", "RequestLoadDocument(",
                         "glfwSetWindowShouldClose(window, GLFW_TRUE);"):
            self.assertIn(fragment, capture)
        self.assertIn("app.capture.ui_screen_index < app.capture.ui_screens.size()", menu)
        thumbs = block(menu, "if (app.capture.ui_thumbs > 0")
        self.assertNotIn("schedule.update", thumbs)
        self.assertLess(thumbs.index("renderPipeline.render_frame("), thumbs.index("++app.capture.ui_thumbs_settle;"))
        self.assertIn("app.capture.ui_thumbs_settle < 28", thumbs)
        self.assertIn("app.capture.ui_thumbs_settle = 0;", thumbs)
        self.assertIn("++app.capture.ui_thumbs_index;", thumbs)

    def test_capture_gate_expires_refused_ordinary_and_live_preview(self):
        for content_ready in (False, True):
            gate = CaptureGateEvaluation()
            self.assertTrue(gate.arm())
            self.assertEqual(gate.decide(44.999, content_ready=content_ready), "Waiting")
            self.assertFalse(gate.arm(44.999))
            self.assertEqual(gate.decide(45, content_ready=content_ready), "TimedOut")
            self.assertEqual(gate.decide(46, settled=True), "TimedOut")
        gate = CaptureGateEvaluation()
        self.assertEqual(gate.decide(45, settled=True), "Waiting")
        gate.arm()
        self.assertEqual(gate.decide(44.999, settled=True), "Ready")
        self.assertEqual(gate.decide(45, settled=True), "TimedOut")

    def test_real_capture_policy_refused_first_candidate_fails_both_modes(self):
        for live in (False, True):
            capture = MenuCaptureEvaluation(live=live)
            for tick in range(45):
                self.assertEqual(capture.frame(tick), "Waiting")
                self.assertEqual(capture.count, 0)
            self.assertEqual(capture.frame(45), "TimedOut")

    def test_real_capture_policy_wait_replay_refusal_and_actual_renders(self):
        for live, needed in ((False, 30), (True, 40)):
            capture = MenuCaptureEvaluation(live=live)
            self.assertEqual(capture.frame(0), "Waiting")
            for tick in range(1, 40):
                self.assertEqual(capture.frame(tick / 100, ready=True), "Waiting")
                self.assertEqual(capture.count, 0)
            # A rejected new candidate may leave an older world drawable.
            self.assertEqual(capture.frame(1, rendered=True, ready=True, failed=True), "Waiting")
            self.assertEqual(capture.count, 0)
            for sample in range(1, needed + 1):
                result = capture.frame(2 + sample / 100, rendered=True, ready=True)
                self.assertEqual(capture.count, sample)
                self.assertEqual(result, "Ready" if live and sample == needed else "Waiting")
            self.assertEqual(capture.frame(3, ready=True), "Ready")

    def test_real_capture_policy_ui_layout_and_readiness_loss(self):
        capture = MenuCaptureEvaluation()
        for tick in range(30):
            self.assertEqual(capture.frame(tick / 100, preview=False), "Waiting")
        self.assertEqual(capture.frame(0.3, preview=False), "Ready")
        for missing in (dict(drawable=False), dict(document=False)):
            self.assertEqual(capture.frame(1, preview=False, **missing), "Waiting")
            self.assertEqual(capture.count, 0)
        self.assertEqual(capture.frame(45, preview=False), "TimedOut")

    def test_refused_source_cannot_be_cleared_by_an_older_successful_build(self):
        for live in (False, True):
            capture = MenuCaptureEvaluation(live=live)
            self.assertEqual(capture.frame(0, failed=True, source_failed=True), "Waiting")
            # An earlier/default candidate can finish after this request was refused.
            for sample in range(1, 100):
                self.assertEqual(capture.frame(sample / 10, rendered=True, ready=True,
                                               source_failed=True), "Waiting")
                self.assertEqual(capture.count, 0)
            self.assertEqual(capture.frame(45, rendered=True, ready=True,
                                           source_failed=True), "TimedOut")
            self.assertEqual(capture.frame(46, rendered=True, ready=True, index=1), "Waiting")
            self.assertEqual(capture.count, 1)

        source = read(CLIENT / "world/WorldgenPreview.cpp")
        admission = block(source, "bool WorldgenPreview::set_candidate(")
        refused = block(admission, "if (!result.ok)")
        self.assertIn("return false;", refused)
        self.assertNotIn("set_params(", refused)
        self.assertLess(admission.index("return false;"), admission.index("m_data_root = data_root;"))
        self.assertLess(admission.index("set_params(result.params, seed);"),
                        admission.index("return true;"))
        candidate = block(read(CLIENT / "app/MenuScreens.cpp"), "if (sig != previewState.lastSig)")
        self.assertIn("previewState.candidate_source_failed = "
                      "!worldgenPreview->set_candidate(resolved, data_root, seedVal);", compact(candidate))

    def test_older_world_cannot_settle_a_pending_or_refused_replacement(self):
        readiness = block(read(CLIENT / "world/WorldgenPreview.h"), "bool candidate_ready() const")
        predicate = re.fullmatch(r"\s*return (.*?);\s*", readiness, re.S).group(1)
        for world, dirty, inflight, failed in ((False, False, False, False),
                                             (True, True, False, False),
                                             (True, False, True, False),
                                             (True, False, False, True),
                                             (True, False, False, False)):
            self.assertEqual(cpp_expression(predicate, **{
                "world_ready()": world, "m_pending_dirty": dirty,
                "m_build_inflight.load()": inflight, "m_last_build_failed": failed}),
                world and not (dirty or inflight or failed))
        for live, required in ((False, 30), (True, 40)):
            capture = MenuCaptureEvaluation(live=live)
            for sample in range(100):
                self.assertEqual(capture.frame(sample / 10, rendered=True, ready=True,
                                               candidate_ready=False), "Waiting")
                self.assertEqual(capture.count, 0)
            for sample in range(required):
                capture.frame(11 + sample / 100, rendered=True, ready=True, candidate_ready=True)
            self.assertEqual(capture.count, required)
            self.assertEqual(capture.frame(12, ready=True, candidate_ready=True), "Ready")
            self.assertEqual(capture.frame(13, rendered=True, ready=True, candidate_ready=False), "Waiting")
            self.assertEqual(capture.count, 0)
            self.assertEqual(capture.frame(45, ready=True, candidate_ready=False), "TimedOut")

    def test_capture_gate_rearms_for_screen_advance_and_mode_changes_only(self):
        gate = CaptureGateEvaluation()
        gate.arm()
        self.assertEqual(gate.decide(44, settled=True), "Ready")
        self.assertTrue(gate.arm(44, index=1))
        self.assertEqual(gate.decide(45), "Waiting")
        for tick in range(45, 89):
            self.assertFalse(gate.arm(tick, index=1))
        self.assertEqual(gate.decide(89), "TimedOut")
        self.assertTrue(gate.arm(89, index=1, thumbnail=True))
        self.assertEqual(gate.decide(90, settled=True), "Ready")
        self.assertFalse(gate.arm(133, index=1, thumbnail=True))
        self.assertEqual(gate.decide(134), "TimedOut")
        gate.call("void reset()")
        self.assertEqual(gate.decide(150, settled=True), "Waiting")
        self.assertTrue(gate.arm(150, index=1, thumbnail=True))

    def test_capture_gate_uses_real_settling_admission_for_wait_replay_and_ui(self):
        menu = block(read(CLIENT / "app/MenuScreens.cpp"), "void RenderMenuScreens(")
        regular = re.sub(r"//[^\n]*", "", block(menu, "else if (app.capture.ui_screenshot_settle < 30)"))
        predicate = re.fullmatch(r"\s*if \((.*?)\)\s*"
                                 r"\+\+app.capture.ui_screenshot_settle;\s*", regular, re.S).group(1)
        for scenic, preview in ((True, False), (False, True), (False, False)):
            gate = CaptureGateEvaluation()
            gate.arm()
            count = 0
            for tick in range(120):
                rendered = tick >= 60 and tick % 2 == 0
                settled = count >= 30  # The shipping ordinary branch captures on the next frame.
                if not settled and cpp_expression(predicate, scene_rendered=rendered,
                                                   scenic=scenic, previewActive=preview):
                    count += 1
                expected = "Ready" if (tick >= 30 if not (scenic or preview) else tick == 119) else "Waiting"
                self.assertEqual(gate.decide(tick / 60, settled=settled), expected)
            self.assertEqual(count, 30)

    def test_capture_target_or_content_loss_cannot_publish_or_extend_deadline(self):
        for drawable, content in ((False, True), (True, False), (False, False)):
            gate = CaptureGateEvaluation()
            gate.arm()
            for tick in range(45):
                self.assertEqual(gate.decide(tick, settled=True, drawable=drawable,
                                            content_ready=content), "Waiting")
                self.assertFalse(gate.arm(tick))
            self.assertEqual(gate.decide(45, settled=True, drawable=drawable,
                                        content_ready=content), "TimedOut")

    def test_capture_deadline_is_armed_before_every_render_and_failure_closes(self):
        source = read(CLIENT / "app/MenuScreens.cpp")
        menu = block(source, "void RenderMenuScreens(")
        setup = block(source, "bool PrepareMenuCapture(")
        capturing = block(setup, "if (capturing)")
        self.assertLess(capturing.index("capture_gate.arm("), capturing.index("capture_gate.decide("))
        self.assertLess(menu.index("if (!PrepareMenuCapture("), menu.index("renderPipeline.render_frame("))
        self.assertRegex(compact(menu), r"if \(!PrepareMenuCapture\([^;]*\)\) return;")
        self.assertIn("const bool capturing = thumbnails_pending || screenshot_pending;", compact(setup))
        self.assertIn("!thumbnails_pending && !app.capture.ui_screens.empty()", menu)
        failure = block(source, "void FailMenuCapture(")
        self.assertIn("previewState.capture_failed = true;", failure)
        self.assertIn("glfwSetWindowShouldClose(window, GLFW_TRUE);", failure)
        self.assertRegex(compact(self.main), r"if \(menuPreviewState.capture_failed && exit_code == 0\) exit_code = 1;")
        self.assertNotIn("static bool s_preview_wait_armed", source)
        self.assertIn("previewState.preview_wait_armed = false;", capturing)

    def test_capture_refusal_missing_document_and_zero_size_reset_settling(self):
        menu = block(read(CLIENT / "app/MenuScreens.cpp"), "void RenderMenuScreens(")
        content = re.search(r"const bool content_ready\s*=\s*(.*?);", read(CLIENT / "app/MenuScreens.cpp"), re.S).group(1)
        for fragment in ("previewState.capture_document_ready", "previewActive && worldgenPreview",
                         "worldgenPreview->world_ready()", "!worldgenPreview->last_build_failed()",
                         "worldgenPreview->candidate_ready()", "!previewState.candidate_source_failed"):
            self.assertIn(fragment, content)
        ready = {"previewState.capture_document_ready": True,
                 "app.menu.menu_backdrop_active": False, "scenic": False,
                "app.menu.live_background": True,
                 "previewActive": True, "expects_preview": True, "worldgenPreview": True,
                 "worldgenPreview->world_ready()": True,
                 "worldgenPreview->candidate_ready()": True,
                 "worldgenPreview->last_build_failed()": False,
                 "previewState.candidate_source_failed": False}
        self.assertTrue(cpp_expression(content, **ready))
        for name in ("previewState.capture_document_ready", "previewActive", "worldgenPreview",
                     "worldgenPreview->world_ready()", "worldgenPreview->last_build_failed()",
                     "worldgenPreview->candidate_ready()", "previewState.candidate_source_failed"):
            refused = dict(ready)
            refused[name] = not refused[name]
            self.assertFalse(cpp_expression(content, **refused))
        ui_only = dict(ready, expects_preview=False, previewActive=False, worldgenPreview=False)
        self.assertTrue(cpp_expression(content, **ui_only))
        ui_only["app.menu.menu_backdrop_active"] = True
        self.assertFalse(cpp_expression(content, **ui_only))
        reset = block(menu, "if (!content_ready || !drawable)")
        for fragment in ("app.capture.ui_screenshot_settle = 0;",
                         "app.capture.ui_preview_settle_after_ready = 0;", "ready_to_capture = false;"):
            self.assertIn(fragment, reset)
        candidate = block(menu, "if (sig != previewState.lastSig)")
        self.assertLess(candidate.index("candidate_source_failed = true;"), candidate.index("ReadPreviewPreset("))
        reader = block(read(CLIENT / "app/MenuScreens.cpp"), "bool ReadPreviewPreset(")
        self.assertIn("Persistence::ReadSavedJson(", reader)
        self.assertIn("!missing", reader)
        self.assertIn("previewState.candidate_source_failed = "
                      "!worldgenPreview->set_candidate(resolved, data_root, seedVal);", compact(candidate))
        setup = block(read(CLIENT / "app/MenuScreens.cpp"), "bool PrepareMenuCapture(")
        self.assertIn("requested && requested->IsVisible()", setup)
        self.assertIn("context->GetDocument(documents - 1)", setup)
        self.assertIn("requested->GetSourceURL().ends_with(", setup)
        self.assertIn("if (armed || capture_width != previewState.capture_width", setup)
        self.assertEqual(setup.count("capture_gate.arm("), 1)
        drawable = re.search(r"const bool drawable = (.*?);", menu[menu.index("const bool expects_preview"):], re.S).group(1)
        for width, height in ((0, 0), (0, 720), (1280, 0), (-1, 720), (1280, -1), (1280, 720)):
            self.assertEqual(cpp_expression(drawable, capture_width=width, capture_height=height),
                             width > 0 and height > 0)

    def test_capture_final_decisions_and_output_errors_precede_advancement(self):
        menu = block(read(CLIENT / "app/MenuScreens.cpp"), "void RenderMenuScreens(")
        setup = block(read(CLIENT / "app/MenuScreens.cpp"), "bool PrepareMenuCapture(")
        self.assertEqual((menu + setup).count("MenuCaptureGate::Result::TimedOut"), 3)
        capture = menu[menu.index("const bool expects_preview"):]
        self.assertIn("ready_to_capture = decision == MenuCaptureGate::Result::Ready;", capture)
        self.assertIn("capture_gate.decide( std::chrono::steady_clock::now(), "
                      "ready_to_capture, drawable, content_ready)", compact(capture))
        self.assertLess(capture.index("MenuCaptureGate::Result::TimedOut"), capture.index("if (ready_to_capture)"))
        for body, writer, advance in ((capture, "if (!WriteUiScreenshot(", "++app.capture.ui_screen_index;"),
                                      (block(menu, "if (app.capture.ui_thumbs > 0"),
                                       "if (!WritePixelBufferPpm(", "++app.capture.ui_thumbs_index;")):
            refusal = block(body, writer)
            self.assertIn("fail_capture(", refusal)
            self.assertIn("return;", refusal)
            self.assertLess(body.index(writer), body.index(advance))
        output = block(read(CLIENT / "app/MenuScreens.cpp"), "bool WritePixelBufferPpm(")
        self.assertLess(output.index("if (!rgba_bytes)"), output.index("std::vector<unsigned char>"))
        self.assertIn("(*rgba_bytes / 4) * 3", output)
        self.assertIn("return WritePixelBufferPpm(shot, width, height, pixels);", output)
        self.assertIn("return false;", block(output, "catch (const std::exception& error)"))

    def test_capture_writer_reports_write_flush_and_close_failures(self):
        writer = block(read(CLIENT / "rendering/PixelIo.cpp"), "bool WritePixelBufferPpm(")
        stream_writer = block(read(CLIENT / "rendering/PixelIo.cpp"), "bool WritePixelBufferPpmStream(")
        self.assertIn("output.write(", stream_writer)
        self.assertIn("return FlushCaptureStream(output);", stream_writer)
        self.assertIn("const bool written = WritePixelBufferPpmStream(output, width, height, pixels);", writer)
        self.assertIn("const bool closed = CloseCaptureFile(output);", writer)
        tail = writer[writer.index("const bool written ="):]
        helper = read(CLIENT / "rendering/PixelIo.h")
        flush = block(helper, "bool FlushCaptureStream(")
        self.assertLess(flush.index("output.flush();"), flush.index("return static_cast<bool>(output);"))
        close = block(helper, "bool CloseCaptureFile(")
        self.assertLess(close.index("FlushCaptureStream(output)"), close.index("output.close();"))
        self.assertIn("return flushed && static_cast<bool>(output);", close)
        failure = block(tail, "if (!written || !closed)")
        self.assertIn("return false;", failure)
        self.assertIn("Failed to finish screenshot artifact", failure)
        self.assertLess(tail.index("if (!written || !closed)"), tail.index("return true;"))

    def test_thumbnail_keys_and_readback_refusals_preserve_batch_progress(self):
        source = read(CLIENT / "app/MenuScreens.cpp")
        pending = re.fullmatch(r"\s*return (.*?);\s*",
                               block(source, "bool MenuThumbnailsPending("), re.S).group(1)
        for requested, index in ((0, 0), (-1, 0), (1, 0), (1, 1), (1, 2), (2, 1)):
            self.assertEqual(cpp_expression(pending, **{
                "app.capture.ui_thumbs": requested, "app.capture.ui_thumbs_index": index}),
                requested > 0 and index < requested)
        menu = block(source, "void RenderMenuScreens(")
        thumbs = block(menu, "if (app.capture.ui_thumbs > 0")
        scene = block(menu, "if (scenic || previewActive)")
        self.assertEqual(compact(block(thumbs, ".settings =")),
                         compact(block(scene, ".settings =")))
        for fragment in (".width = capture_width", ".height = capture_height",
                         ".document = previewState.capture_document",
                         ".renderer_target = renderPipeline.resize_generation()",
                         ".camera = previewState.camera_revision.observe(MenuCameraState(*camera))",
                         ".wireframe = app.overlay.wireframe_mode"):
            self.assertIn(fragment, thumbs)
        self.assertLess(thumbs.index("camera->updateCameraVectors();"), thumbs.index("thumbnail_key{"))
        changed = block(thumbs, "if (previewState.capture_key != thumbnail_key)")
        self.assertIn("app.capture.ui_thumbs_settle = 0;", changed)
        self.assertIn("previewState.capture_key = thumbnail_key;", changed)
        self.assertNotIn("capture_gate.arm", changed)
        zero = block(thumbs, "if (capture_width <= 0 || capture_height <= 0)")
        self.assertIn("app.capture.ui_thumbs_settle = 0;", zero)
        self.assertIn("return;", zero)
        self.assertIn("app.capture.ui_thumbs_index >= app.capture.ui_thumbs && "
                      "app.capture.ui_screen_index >= app.capture.ui_screens.size()", compact(thumbs))
        readback = block(source, "bool WriteUiScreenshot(")
        self.assertRegex(compact(readback), r"if \(!WritePixelBufferPpm\(shot, width, height\)\) return false;")
        self.assertLess(readback.index("return false;"), readback.index("UI screenshot written"))

    def test_blur_reuses_geometry_and_kernels_without_changing_the_passes(self):
        backend = read(CLIENT / "ui/gl3/RmlUi_Renderer_GL3.cpp")
        quad = block(backend, "void RenderInterface_GL3::DrawFullscreenQuad(Rml::Vector2f")
        identity = block(quad, "if (uv_offset == Rml::Vector2f() && uv_scaling == Rml::Vector2f(1.f))")
        self.assertEqual(compact(identity), "DrawFullscreenQuad(); return;")
        hit = block(quad, "if (const auto* cached = filter_quad_cache.find(key))")
        self.assertNotIn("CompileGeometry", hit)
        self.assertNotIn("ReleaseGeometry", hit)
        self.assertIn("return;", hit)
        self.assertIn("filter_quad_cache.store(key, geometry)", quad)
        kernel = block(backend, "static void SetBlurWeights(")
        hit = block(kernel, "if (const auto* cached = kernels.find(key))")
        self.assertIn("programs.set(UniformId::Weights, *cached)", hit)
        self.assertNotIn("Exp(", hit)
        self.assertIn("kernels.store(key, weights)", kernel)

    def test_nullable_frame_scan_count_requires_v2_for_all_capture_paths(self):
        writer = compact(block(read(CLIENT / "rendering/FrameScan.cpp"),
                               "bool WriteFrameScanReport("))
        self.assertIn('j["schema"] = "luminumbra.frame_scan.v2";', writer)
        self.assertIn('foliage["instances"] = report.foliage_instance_count_known ? '
                      'nlohmann::json(report.foliage_instances) : nlohmann::json(nullptr);', writer)
        self.assertIn('foliage["instance_capacity"] = report.foliage_instance_capacity;', writer)
        self.assertIn('j["foliage"] = std::move(foliage);', writer)
        for source in (self.main, read(CLIENT / "rendering/SceneSurvey.cpp")):
            self.assertIn("WriteFrameScanReport(", source)
            self.assertNotIn("luminumbra.frame_scan.", source)

    def test_recorder_propagates_writer_failure_and_checks_stream_state(self):
        record = compact(block(self.collector, "bool FrameRecorder::record("))
        self.assertTrue(record.startswith("if (!active()) return false; return write_csv_row(m_out,"))
        self.assertEqual(compact(block(self.header, "bool active() const")),
                         "return m_out.is_open() && m_out.good();")

    def test_worker_counters_reach_frame_totals_csv_and_split_log(self):
        for name in ("worker_dispatched", "worker_completed", "worker_stale_rejected",
                     "worker_queue_age_frames"):
            self.assertIn(f"std::uint64_t {name} = 0;", self.header)
            self.assertIn(f"total.{name}", self.collector)
            self.assertIn(f"foliage.{name}", self.collector)
            self.assertIn(f"foliage_attribution.{name}", self.main)
            self.assertIn(f"m_rebuild_attribution.{name}", self.foliage)
        self.assertIn("std::max(total.worker_queue_age_frames, rebuild.worker_queue_age_frames)",
                      compact(self.collector))

    def test_worker_budget_follows_every_rendered_frame_including_nested_loops(self):
        self.assertNotIn("foliage->begin_ground_frame();", self.main)
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        constructor = block(pipeline, "RenderPipeline::RenderPipeline()")
        self.assertIn("m_foliage_pass->begin_ground_frame();", constructor)
        render = block(pipeline, "void RenderPipeline::render_frame(")
        self.assertIn("m_prev_time = m_wall_clock_time;", render)
        self.assertEqual(render.count("m_foliage_pass->begin_ground_frame();"), 1)
        self.assertGreater(render.index("m_foliage_pass->begin_ground_frame();"),
                           render.index("dispatch_stages(camera, deferred_only_capture);"))
        self.assertTrue(compact(render).endswith("m_foliage_pass->begin_ground_frame();"))
        # Every nested loop uses this common boundary, including callers that do
        # not rebuild foliage themselves (survey, boot metrics, menu screenshots).
        for path in ("main_client.cpp", "world/WorldgenPreview.cpp",
                     "rendering/SceneSurvey.cpp", "app/MenuScreens.cpp",
                     "core/ScenarioRunnerCapture.cpp"):
            self.assertIn("render_frame(", read(CLIENT / path))
        self.assertEqual(self.foliage.count("prepare_ground_samples(chunk)"), 2)
        self.assertIn("if (!m_ground_frame_driven) m_ground_queue.begin_frame(); "
                      "else m_ground_queue.clear_stats();", compact(self.foliage))
        queue = read(CLIENT / "rendering/FoliageGroundWork.h")
        self.assertIn("kInFlight = 8;", queue)
        self.assertIn("kPerFrame = 4;", queue)
        self.assertNotIn("std::function", queue)
        self.assertNotIn("glBind", queue)
        self.assertNotIn("JobSystem::wait", self.foliage)
        self.assertIn("m_ground_queue.invalidate(key);", self.foliage)
        self.assertIn("m_ground_queue.invalidate();", self.foliage)
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        self.assertIn("m_foliage_pass->attach_job_system(job_system);", pipeline)

    def test_ground_query_publication_releases_resident_payloads_on_both_paths(self):
        synchronous = compact(block(self.foliage, "if (!mesh.query)"))
        self.assertIn("mesh.query = std::make_shared<const FoliageGroundMesh>(", synchronous)
        self.assertIn("mesh.payload.reset();", synchronous)
        self.assertLess(synchronous.index("mesh.payload->indices);"),
                        synchronous.index("mesh.payload.reset();"))
        self.assertLess(self.foliage.index("mesh.payload.reset();"),
                        self.foliage.index("mesh.query->sample(x, z);"))
        polling = block(self.foliage, "void FoliagePass::poll_ground_builds(")
        publication = compact(block(polling, "if (resident != column->second.meshes.end())"))
        self.assertEqual(publication, "resident->second.query = mesh.query; "
                         "resident->second.payload.reset();")
        # Only validated completions publish; stale or failed jobs are discarded.
        worker = read(CLIENT / "rendering/FoliageGroundWork.h")
        polling = compact(block(worker, "void poll(Validate validate, Consume consume)"))
        self.assertIn("if (slot.invalidated || !validate(slot.build->input)) "
                      "++m_stats.stale_rejected; else if (!slot.build->failed) "
                      "consume(*slot.build); slot.build.reset();", polling)
        self.assertIn("const FoliageGroundRequest input;", worker)
        self.assertIn("queries.push_back({mesh.id, {}, std::move(query)});", worker)
        self.assertNotIn("queries.push_back({mesh.id, mesh.payload,", worker)

    def test_preview_rebuilds_current_support_even_with_cached_scatter_inputs(self):
        preview = read(CLIENT / "world/WorldgenPreview.cpp")
        rebuild = block(preview, "void WorldgenPreview::rebuild_foliage_if_needed(")
        cached = block(rebuild, "if (m_last_foliage_generation != m_rebuild_generation)")
        self.assertIn("m_foliage_scatter.clear();", cached)
        self.assertNotIn("return;", cached.split("for (", 1)[0])
        self.assertNotIn("rebuild_instances(", cached)
        self.assertNotIn("m_last_foliage_generation == m_rebuild_generation", rebuild)
        self.assertIn("Rendering::FoliagePass::Preparation::Complete", rebuild)
        self.assertEqual(rebuild.count("rebuild_instances("), 1)
        for entry in ("bool WorldgenPreview::render(", "bool WorldgenPreview::render_to_backbuffer("):
            self.assertIn("rebuild_foliage_if_needed(pipeline);", block(preview, entry))

    def test_sweep_qualification_and_capture_callers_require_complete_preparation(self):
        sweep = read(CLIENT / "core/scenarios/WorldVisualSweep.cpp")
        # Scatter is now built after residency; warmup has no stale spawn scatter.
        self.assertEqual(sweep.count("rebuild_instances("), 1)
        self.assertEqual(sweep.count("FoliagePass::Preparation::Complete"), 1)
        self.assertGreater(sweep.index("chunk_scatter = BuildSweepFoliageScatter(world_system);"),
                           sweep.index("if (!streaming_ready)"))
        drive = block(read(CLIENT / "core/ScenarioRunnerDrive.cpp"),
                      "bool ScenarioRunnerImpl::onPreRenderFoliage()")
        self.assertIn("FoliagePass::Preparation::Complete", drive)
        update = block(self.main, "static void UpdateFoliageScatter(")
        preparation = block(self.main, "static bool CompleteFoliagePreparation(")
        self.assertIn("CompleteFoliagePreparation(g_app, scenario_config, free_camera_active)",
                      compact(update))
        for mode in ("scenario_config.active()", "capture.scene_active",
                     "capture.render_benchmark_path.empty()", "capture.frame_scan_active",
                     "capture.render_parity_active", "capture.timelapse_frames > 0",
                     "capture.survey_active", "free_camera_active"):
            self.assertIn(mode, preparation)
        self.assertIn("g_app.hud.freeCamera.active()", self.main)
        self.assertIn("FoliagePass::Preparation::Complete", update)
        self.assertIn("FoliagePass::Preparation::Deferred", update)
        rebuild = compact(block(self.foliage, "void FoliagePass::rebuild_instances("))
        self.assertIn("if (preparation == Preparation::Complete) m_worker_ground_active = false;",
                      rebuild)
        self.assertIn("preparation == Preparation::Complete ? std::numeric_limits<int>::max() : 4;",
                      rebuild)
        gpu = compact(block(self.foliage, "bool FoliagePass::rebuild_instances_gpu("))
        self.assertIn("m_readback_enabled || preparation == Preparation::Complete", gpu)

    def test_worker_polling_preserves_generation_safe_gpu_readback(self):
        rebuild = block(self.foliage, "void FoliagePass::rebuild_instances(")
        signature = rebuild.index("std::uint64_t sig =")
        self.assertLess(rebuild.index("poll_ground_builds(chunks, camera_pos);"), signature)
        # Frozen and unchanged inputs may drain their matching snapshots. A
        # changed input must advance its generation before consuming GPU output.
        before_signature = rebuild[:signature]
        frozen = block(before_signature, "if (m_qualification.frozen_inputs)")
        self.assertEqual(before_signature.count("poll_foliage_readback();"),
                         frozen.count("poll_foliage_readback();"))
        changed = rebuild[rebuild.index("m_uploaded_input_hash.reset();", signature):]
        self.assertLess(changed.index("++m_build_generation;"),
                        changed.index("poll_foliage_readback();"))
        self.assertLess(changed.index("m_gpu_generated_count.reset();"),
                        changed.index("poll_foliage_readback();"))
    def test_sampler_availability_is_in_both_signatures_before_cache_reuse(self):
        rebuild = block(self.foliage, "void FoliagePass::rebuild_instances(")
        reuse = rebuild.index("if (m_scatter_built && sig == m_last_scatter_sig")
        # Evaluate the actual availability predicate in each signature for both
        # transitions, rather than relying on a phase/configuration change.
        for mixer in ("mix", "config_mix"):
            match = re.search(r"\b" + mixer + r"\((query != nullptr) \? (\d+)ull : (\d+)ull\);",
                              rebuild[:reuse])
            self.assertIsNotNone(match, mixer + " must include sampler availability")
            values = [int(match.group(2)) if cpp_expression(match.group(1),
                      query=1 if present else None, nullptr=None) else int(match.group(3))
                      for present in (False, True)]
            self.assertNotEqual(values[0], values[1])
        self.assertGreater(rebuild.index("query == nullptr"), reuse)
        native = read(ROOT / "test/rendering/foliage_invalidation_test.cpp")
        for name, initial in (("SamplerLossInvalidatesCompletedScatter", "true"),
                              ("SamplerRestorationInvalidatesInactiveScatter", "false")):
            test = block(native, "TEST_F(FoliageInvalidationTest, " + name + ")")
            self.assertIn("ExpectSamplerTransition(" + initial + ")", test)
        transition = block(native, "static void ExpectSamplerTransition(")
        for fragment in ("for (const bool gpu : {false, true})",
                         "for (const bool rendered_ground : {false, true})",
                         "EXPECT_EQ(pass.build_generation(), generation + 1);",
                         "EXPECT_EQ(pass.build_generation(), generation + 2);",
                         "EXPECT_EQ(changed.uploaded_bytes, 0u);",
                         "ExpectSame(before, Records(pass, gpu));"):
            self.assertIn(fragment, transition)
        self.assertIn("rendering/foliage_invalidation_test.cpp", read(ROOT / "test/CMakeLists.txt"))

    def test_froxel_publishes_programs_and_volumes_only_after_complete_initialization(self):
        source = read(CLIENT / "rendering/passes/FroxelPass.cpp")
        # The lazy-init body lives in one function shared by prewarm and execute_inject.
        inject = block(source, "bool FroxelPass::ensure_initialized(")
        self.assertIn("if (m_initialization_state == InitializationState::Uninitialized)", inject)
        attempt = block(inject, "if (m_initialization_state == InitializationState::Uninitialized)")
        shader_guard = "if (!pending.inject || !pending.integrate)"
        volume_guard = 'if (!make_volume(pending.scatter, "froxel.scatter")'
        self.assertIn("return false;", block(attempt, shader_guard))
        self.assertIn("return false;", block(attempt, volume_guard))
        self.assertLess(attempt.index(shader_guard), attempt.index(volume_guard))
        self.assertIn('!make_volume(pending.integrated, "froxel.integrated")', attempt)
        for program in ("inject", "integrate"):
            self.assertRegex(attempt[:attempt.index(volume_guard)],
                             rf"!Rhi::prepare_compute\(\s*pending\.{program}\.handle\(\)")
        prepare = block(read(CLIENT / "rendering/rhi/gl/Program.cpp"), "bool prepare_compute(")
        self.assertLess(prepare.index("ValidateReflectedLayout("), prepare.index("linked->compute ="))
        self.assertIn("return false;", block(prepare, "if (!result.ok)"))
        members = (("m_inject_program", "inject"), ("m_integrate_program", "integrate"),
                   ("m_scatter_tex", "scatter"), ("m_integrated_tex", "integrated"))
        ready = attempt.index("m_initialization_state = InitializationState::Ready;")
        for member, pending in members:
            assignment = f"{member} = std::move(pending.{pending});"
            self.assertEqual(inject.count(member + " ="), 1)
            self.assertLess(attempt.index(volume_guard), attempt.index(assignment))
            self.assertLess(attempt.index(assignment), ready)
        owners = block(source, "struct PendingFroxelResources")
        for member in ("inject", "integrate"):
            self.assertIn(f"Rhi::Program {member}{{}};", owners)
            self.assertIn("reset();", block(read(CLIENT / "rendering/rhi/Program.h"), "~Program()"))
        for member in ("scatter", "integrated"):
            self.assertIn(f"Rhi::StorageImage {member};", owners)
        self.assertIn("reset();", block(read(CLIENT / "rendering/rhi/Compute.h"), "~StorageImage()"))
        self.assertIn("image.allocate(", block(attempt, "auto make_volume ="))
        backend = read(CLIENT / "rendering/rhi/gl/Compute.cpp")
        make_volume = compact(block(backend, "bool StorageImage::allocate("))
        self.assertIn("if (!name) return false;", make_volume)
        self.assertIn("glGetTexParameteriv(GL_TEXTURE_3D, GL_TEXTURE_IMMUTABLE_FORMAT, &immutable);", make_volume)
        self.assertLess(make_volume.index("if (immutable != GL_TRUE) return false;"),
                        make_volume.index("*this = std::move(pending);"))
        self.assertIn("glDeleteTextures(", block(backend, "void StorageImage::reset()"))
        self.assertIn("if (file.bad() || source.fail()) return {};", compact(attempt))

    def test_froxel_failure_is_latched_until_explicit_destroy_and_retry_is_registered(self):
        source = read(CLIENT / "rendering/passes/FroxelPass.cpp")
        inject = compact(block(source, "bool FroxelPass::ensure_initialized("))
        failed = "if (m_initialization_state == InitializationState::Failed) return false;"
        attempt = "m_initialization_state = InitializationState::Failed;"
        self.assertIn(failed, inject)
        self.assertLess(inject.index(failed), inject.index(attempt))
        self.assertLess(inject.index("if (ctx.frozen_replay) return false;"), inject.index(attempt))
        self.assertLess(inject.index(attempt), inject.index("PendingFroxelResources pending;"))
        integrate = compact(block(source, "void FroxelPass::execute_integrate("))
        self.assertIn("m_initialization_state != InitializationState::Ready", integrate)
        destroy = compact(block(source, "void FroxelPass::destroy()"))
        self.assertTrue(destroy.endswith("m_initialization_state = InitializationState::Uninitialized;"))
        native = read(ROOT / "test/rendering/pass_context_test.cpp")
        regression = block(native, "TEST(PassContext, FroxelInitializationFailureCleansUpAndRequiresExplicitRetry)")
        for fragment in ("failure < 9", "calls.failed_shader =", "calls.failed_texture =",
                         "calls.failed_storage =", "calls.invalid_layout =", "failure == 7",
                         "EXPECT_THROW(pass.execute_inject(ctx, root), std::runtime_error);",
                         "EXPECT_EQ(calls.live_programs, 0);", "EXPECT_EQ(calls.live_textures, 0);",
                         "EXPECT_FALSE(pass.execute_inject(ctx, root));", "pass.destroy();",
                         "ASSERT_TRUE(pass.execute_inject(ctx, root));",
                         "EXPECT_EQ(calls.texture_calls, textures + 2);",
                         "EXPECT_EQ(calls.dispatches, 2);"):
            self.assertIn(fragment, regression)
        self.assertIn("TEST(PassContext, FroxelOffAndUninitializedFrozenReplayDoNotAllocateOrLatchFailure)", native)
        self.assertIn("rendering/pass_context_test.cpp", read(ROOT / "test/CMakeLists.txt"))

    def test_froxel_prewarm_and_first_injection_share_one_gated_init_path(self):
        source = read(CLIENT / "rendering/passes/FroxelPass.cpp")
        header = compact(read(CLIENT / "rendering/passes/FroxelPass.h"))
        self.assertIn("bool prewarm(const RenderContext& ctx, const std::filesystem::path& root_path);", header)
        self.assertIn("bool ensure_initialized(const RenderContext& ctx, const std::filesystem::path& root_path);",
                      header)
        init = compact(block(source, "bool FroxelPass::ensure_initialized("))
        # Only the shared function may create programs or volumes.
        self.assertEqual(source.count("create_compute_program(source.str().c_str())"), 1)
        self.assertEqual(init.count("create_compute_program(source.str().c_str())"), 1)
        self.assertTrue(init.endswith("return true;"))
        prewarm = compact(block(source, "bool FroxelPass::prewarm("))
        self.assertLess(prewarm.index("if (ctx.volumetric_quality <= 0) { return true; }"),
                        prewarm.index("return ensure_initialized(ctx, root_path);"))
        self.assertNotIn("PendingFroxelResources", prewarm)
        inject = compact(block(source, "bool FroxelPass::execute_inject("))
        gate = "if (ctx.volumetric_quality <= 0) { return true; }"
        shared = "if (!ensure_initialized(ctx, root_path)) { return false; }"
        self.assertLess(inject.index(gate), inject.index(shared))
        self.assertLess(inject.index(shared), inject.index(".dispatch("))
        self.assertIn(".preserve_for_replay = true", inject)
        self.assertNotIn("PendingFroxelResources", inject)
        # The pipeline entry point forwards the frozen-replay and quality inputs unchanged.
        pipeline = compact(block(read(CLIENT / "rendering/RenderPipeline.cpp"),
                                 "void RenderPipeline::prewarm_lazy_programs()"))
        self.assertIn("ctx.frozen_replay = m_far_world_paired;", pipeline)
        self.assertIn("ctx.volumetric_quality = m_volumetric_quality;", pipeline)
        self.assertIn("pipeline.m_froxel_pass->prewarm(context, pipeline.m_root_path);", pipeline)
        # World entry calls it from the existing PrepareHorizon stage, after the refusal
        # path, and no stage label or enumerator was added for it.
        main = read(CLIENT / "main_client.cpp")
        stage = main.split("case WorldEntryStage::PrepareHorizon:", 1)[1].split(
            "case WorldEntryStage::Activate:", 1)[0]
        # A visited world has no entry stages, so entering it builds the programs itself.
        visit = block(main, "const auto enter_visited_world =")
        self.assertEqual(stage.count("renderPipeline.prewarm_lazy_programs();"), 1)
        self.assertEqual(visit.count("renderPipeline.prewarm_lazy_programs();"), 1)
        self.assertEqual(main.count("renderPipeline.prewarm_lazy_programs();"), 2)
        self.assertLess(stage.index("return WorldEntryResult::Failed;"),
                        stage.index("renderPipeline.prewarm_lazy_programs();"))
        self.assertRegex(compact(read(CLIENT / "rendering/RenderPipeline.h")),
                         r"void prewarm_lazy_programs\(\);")
        # The unchanged per-frame stage keeps its GPU timer scope around execute_inject.
        stage_src = compact(block(read(CLIENT / "rendering/RenderPipeline.cpp"),
                                  "void RenderPipeline::execute_stage_froxel_inject("))
        self.assertLess(stage_src.index("begin_gpu_pass_timer(GpuTimerPass::FroxelInject);"),
                        stage_src.index("m_froxel_pass->execute_inject(ctx, m_root_path)"))
        self.assertLess(stage_src.index("m_froxel_pass->execute_inject(ctx, m_root_path)"),
                        stage_src.index("end_gpu_pass_timer(GpuTimerPass::FroxelInject);"))

    def test_luminance_meter_prewarm_shares_one_build_path_with_the_lazy_fallback(self):
        source = read(CLIENT / "rendering/passes/LuminanceMeterPass.cpp")
        header = compact(read(CLIENT / "rendering/passes/LuminanceMeterPass.h"))
        self.assertIn("bool prewarm(const RenderContext& ctx, const std::filesystem::path& root_path);", header)
        prewarm = compact(block(source, "bool LuminanceMeterPass::prewarm("))
        self.assertLess(prewarm.index("if (ctx.frozen_replay) { return false; }"),
                        prewarm.index("return ensure_reduce_program(root_path);"))
        self.assertNotIn("m_readback", prewarm)
        build = block(source, "bool LuminanceMeterPass::ensure_reduce_program(")
        self.assertEqual(build.count("create_compute_program("), 1)
        self.assertEqual(source.count("create_compute_program("), 2)  # builder call and factory definition
        self.assertNotIn("m_readback", build)
        execute = compact(block(source, "bool LuminanceMeterPass::execute("))
        self.assertIn("if (!ensure_reduce_program(root_path)) { return false; }", execute)
        pipeline = compact(block(read(CLIENT / "rendering/RenderPipeline.cpp"),
                                 "void RenderPipeline::prewarm_lazy_programs()"))
        self.assertIn("pipeline.m_luminance_meter_pass->prewarm(context, pipeline.m_root_path);", pipeline)
        self.assertNotIn("if (m_auto_exposure_metered", pipeline)
        tests = read(ROOT / "test/rendering/pass_context_test.cpp")
        for name in ("LuminanceMeterPrewarmBuildsProgramBeforeFirstMeteredFrameAndFirstFrameCreatesNothing",
                     "LuminanceMeterPrewarmKeepsFrozenReplayAndLazyFallbackGates"):
            self.assertRegex(tests, r"TEST\(PassContext,\s*" + name + r"\)")

    def test_glass_and_lightning_prewarm_share_one_build_path_with_the_lazy_fallback(self):
        glass_src = read(CLIENT / "rendering/passes/GlassOitPass.cpp")
        glass_hdr = compact(read(CLIENT / "rendering/passes/GlassOitPass.h"))
        self.assertIn("bool prewarm(const RenderContext& ctx, const std::filesystem::path& root_path);", glass_hdr)
        # Only the two per-shader builders may construct the OIT programs; build_shaders
        # (prewarm and the lazy first glass frame) and the reload path both go through
        # them, and prewarm never touches the targets.
        self.assertEqual(glass_src.count("std::make_unique<Shader>("), 2)
        for builder in ("void GlassOitPass::build_accum_shader(",
                        "void GlassOitPass::build_resolve_shader("):
            self.assertEqual(compact(block(glass_src, builder)).count("std::make_unique<Shader>("), 1)
        build = compact(block(glass_src, "void GlassOitPass::build_shaders("))
        self.assertIn("build_accum_shader(root_path); build_resolve_shader(root_path);", build)
        reload = compact(block(glass_src, "bool GlassOitPass::reload_missing_shaders("))
        self.assertLess(reload.index("if (ctx.frozen_replay || !m_shaders_built) { return false; }"),
                        reload.index("build_accum_shader(root_path);"))
        self.assertNotIn("create_targets", reload)
        self.assertNotIn("build_shaders(", reload)
        prewarm = compact(block(glass_src, "bool GlassOitPass::prewarm("))
        self.assertLess(prewarm.index("if (ctx.frozen_replay) { return false; }"),
                        prewarm.index("build_shaders(root_path);"))
        self.assertNotIn("create_targets", prewarm)
        self.assertNotIn("glGenTextures", prewarm)
        accum = compact(block(glass_src, "void GlassOitPass::execute_accum("))
        self.assertLess(accum.index("if (ctx.frozen_replay) return; "),
                        accum.index("build_shaders(input.root_path);"))
        self.assertLess(accum.index("build_shaders(input.root_path);"),
                        accum.index("create_targets(ctx, scene)"))
        self.assertEqual(glass_src.count("create_targets(ctx, scene)"), 1)  # the single first-frame use
        lighting_src = read(CLIENT / "rendering/passes/LightingPass.cpp")
        self.assertEqual(lighting_src.count('"res/shaders/lightning_overlay.vert"'), 1)
        prewarm = compact(block(lighting_src, "bool LightingPass::prewarm_lightning_overlay("))
        self.assertLess(prewarm.index("if (ctx.frozen_replay || m_root_path.empty()) { return false; }"),
                        prewarm.index("build_lightning_overlay_shader();"))
        strike = compact(block(lighting_src, "void LightingPass::execute_lightning_overlay("))
        self.assertLess(strike.index("if (ctx.frozen_replay) return; build_lightning_overlay_shader();"),
                        strike.index("m_lightning_overlay_shader->ProgramGeneration()"))
        pipeline = compact(block(read(CLIENT / "rendering/RenderPipeline.cpp"),
                                 "void RenderPipeline::prewarm_lazy_programs()"))
        self.assertIn("ctx.frozen_replay = m_far_world_paired;", pipeline)
        self.assertIn("pipeline.m_glass_oit_pass->prewarm(context, pipeline.m_root_path);", pipeline)
        self.assertIn("pipeline.m_lighting_pass->prewarm_lightning_overlay(context);", pipeline)
        # A failed build stays enumerable so the roster reload can recover it, and the
        # reload-all path first rebuilds any glass program that validation deleted.
        roster = compact(block(read(CLIENT / "rendering/RenderPipeline.cpp"),
                               "void RenderPipeline::enumerate_shaders("))
        self.assertIn('visit("lightning_overlay", m_lighting_pass->lightning_overlay_shader().get());', roster)
        reload = compact(block(read(CLIENT / "rendering/RenderPipeline.cpp"),
                               "RenderPipeline::ShaderReloadReport RenderPipeline::reload_all_shaders("))
        self.assertLess(reload.index("m_glass_oit_pass->reload_missing_shaders(glass_ctx, m_root_path);"),
                        reload.index("enumerate_shaders("))
        self.assertIn("glass_ctx.frozen_replay = m_far_world_paired;", reload)
        # An explicit reload is the only thing that clears the lightning latch, and every
        # layout-rejected program (deleted, so absent from the roster) lands in the report
        # and in shader health.
        self.assertLess(reload.index("m_lighting_pass->reload_rejected_lightning_overlay(glass_ctx);"),
                        reload.index("enumerate_shaders("))
        self.assertIn("enumerate_layout_rejections(", reload)
        self.assertIn("report.add_failure(name, reason);", reload)
        self.assertIn("++report.rejected;", reload)
        health = compact(block(read(CLIENT / "rendering/RenderPipeline.cpp"),
                               "std::vector<RenderPipeline::ShaderHealthEntry> RenderPipeline::get_shader_health("))
        self.assertIn("enumerate_layout_rejections(", health)
        rejections = compact(block(read(CLIENT / "rendering/RenderPipeline.cpp"),
                                   "void RenderPipeline::enumerate_layout_rejections("))
        for accessor in ("lightning_overlay_rejection()", "accum_rejection()", "resolve_rejection()"):
            self.assertIn(accessor, rejections)
        strike = compact(block(lighting_src, "void LightingPass::execute_lightning_overlay("))
        self.assertLess(strike.index("if (!m_lightning_overlay_rejection.empty()) return;"),
                        strike.index("build_lightning_overlay_shader();"))
        prewarm = compact(block(lighting_src, "bool LightingPass::prewarm_lightning_overlay("))
        self.assertIn("if (!m_lightning_overlay_shader && m_lightning_overlay_rejection.empty()) {", prewarm)
        self.assertIn("m_lightning_overlay_rejection.clear();",
                      compact(block(lighting_src, "void LightingPass::reset_shader(")))
        native = compact(read(ROOT / "test/rendering/pass_context_test.cpp"))
        for name in ("GlassPrewarmBuildsOnlyShadersAndFirstFrameReusesThemWithIdenticalPixels",
                     "GlassPrewarmKeepsFrozenReplayAndLazyFallbackGates",
                     "LightningPrewarmBuildsOverlayBeforeFirstStrikeAndMatchesLazyPixels",
                     "LightningPrewarmKeepsFrozenReplayAndLazyFallbackGates",
                     "LightningLayoutRejectionIsLatchedUntilExplicitReload",
                     "ReloadReportAndHealthShowLayoutRejectedShaders"):
            self.assertIn(f"TEST(PassContext, {name})", native)

    def test_shader_reload_report_counts_only_usable_previous_programs_as_kept(self):
        reload = block(read(CLIENT / "rendering/RenderPipeline.cpp"),
                       "RenderPipeline::ShaderReloadReport RenderPipeline::reload_all_shaders(")
        roster = compact(block(reload, "enumerate_shaders("))
        reload = compact(reload)
        self.assertIn("if (!shader) return; ++report.attempted;", roster)
        self.assertIn("if (reload_shader(name, shader)) { ++report.reloaded; } else { "
                      "if (shader->IsValid()) { ++report.kept; } else { ++report.rejected; } "
                      'report.failures.push_back(std::string(name) + ": " + shader->Diagnostic()); }', roster)
        report = block(read(CLIENT / "rendering/RenderPipeline.h"), "struct ShaderReloadReport")
        self.assertIn("int rejected = 0;", report)
        failure = compact(block(report, "void add_failure("))
        self.assertIn("++attempted; ++rejected;", failure)
        self.assertNotIn("++kept", failure)
        self.assertIn("Shader reload-all: {} attempted, {} swapped, {} kept prior program, {} rejected{}", reload)
        self.assertIn("report.kept, report.rejected,", reload)
        self.assertIn('LUMINUMBRA_CORE_WARN(" shader reload failed: {}", failure);', reload)
        native = block(read(ROOT / "test/rendering/pass_context_test.cpp"),
                       "TEST(PassContext, ReloadReportCountsRejectedShadersSeparatelyFromKept)")
        self.assertNotIn("HiddenGlContext", native)
        self.assertIn('report.add_failure("x", "layout rejected: y");', native)

    def test_job_callback_state_outlives_shutdown_on_returns_and_dispatch_exceptions(self):
        source = read(ROOT / "test/common/JobSystem_test.cpp")
        # Declaration order protects fatal assertion returns and partial dispatch
        # exceptions; a successful wait alone cannot establish that contract.
        sites = (
            ("DispatchRunsThousandsOfIndependentJobs", "RunningJobSystem system;",
             ("std::atomic<int> completed{0};", "std::mutex mutex;", "std::condition_variable completed_cv;")),
            ("BatchDispatchCompletesManyIndependentBatches", "RunningJobSystem system;",
             ("std::array<std::atomic<int>, kBatchCount> batch_counts;", "std::atomic<int> completed{0};",
              "std::mutex mutex;", "std::condition_variable completed_cv;")),
            ("BoundedDispatchRetainsPayloadUntilExecutionThenReleasesStorage", "GatedSingleWorker system;",
             ("std::atomic<int> completed{0};",)),
            *[(name, "GatedSingleWorker gated;", ("std::mutex order_mutex;", "std::vector<int> completion_order;"))
              for name in ("HighJobsCompleteBeforeQueuedNormalBacklog", "NormalJobsAreNotStarvedByHighBacklog",
                           "RuntimeStatsReportPerLaneQueueDepths")],
            ("BatchCountersCanBeReusedAcrossSequentialBatches", "RunningJobSystem system;",
             ("std::atomic<int> completed{0};",)),
            ("RingGrowsAndRecyclesAcrossManyCycles", "RunningJobSystem system;",
             ("std::atomic<long long> grand_total{0};", "std::atomic<int> ran{0};")),
            ("NestedDispatchCompletesFully", "RunningJobSystem system;",
             ("std::atomic<int> inner_ran{0};", "std::mutex handles_mutex;",
              "std::vector<Luminumbra::JobHandle> inner_handles;")),
            ("ThrowingJobsStillDrainTheBarrier", "RunningJobSystem system;",
             ("std::atomic<int> survived{0};", "std::atomic<int> after{0};")),
        )
        for name, owner, declarations in sites:
            with self.subTest(site=name):
                test = block(source, ", " + name + ")")
                for declaration in declarations:
                    self.assertLess(test.index(declaration), test.index(owner))
        completion = block(source, "void CheckCaptureCompletion(")
        self.assertLess(completion.index("std::atomic<int> reused{0};"),
                        completion.index("Luminumbra::JobSystem job_system;"))
        throughput = read(ROOT / "test/common/jobsystem_throughput_test.cpp")
        self.assertLess(throughput.index("std::atomic<int> completed{0};"),
                        throughput.index("Luminumbra::JobSystem job_system;"))
        # Shared payloads own their captures; the explicit close/reject test
        # cannot run callbacks after its already-completed shutdown.
        bounded = block(source, ", BoundedDispatchChecksBothLanesAndDrainsAcceptedPayloadsOnClose)")
        self.assertIn("std::make_shared<std::atomic<int>>(0)", bounded)
        closed = block(source, ", DispatchAfterShutdownRejectsWithoutHang)")
        self.assertLess(closed.index("job_system.shutdown();"), closed.index("dispatch_batch("))
        self.assertIn("common/JobSystem_test.cpp", read(ROOT / "test/CMakeLists.txt"))

    def test_metadata_replacement_does_not_upload_a_redundant_command(self):
        gpu = block(self.foliage, "bool FoliagePass::rebuild_instances_gpu(")
        self.assertIn("const bool initialize_command = !m_metadata_valid;", gpu)
        reset = compact(block(gpu, "if (initialize_command || !metadata_changed)"))
        for operation in ("m_count_ssbo.update(0, sizeof(draw_command), draw_command)",
                          "m_rebuild_attribution.uploaded_bytes += sizeof(draw_command);",
                          "++m_rebuild_attribution.uploads;"):
            self.assertIn(operation, reset)
        self.assertEqual(gpu.count("sizeof(draw_command), draw_command)"), 1)
        # Count never consumes the old command. Prefix writes every word, then
        # the storage barrier makes those writes visible before emit/draw.
        scatter = read(ROOT / "res/shaders/grass_scatter.comp")
        for name in ("append_count", "draw_vertex_count", "draw_instance_count",
                     "draw_first_vertex", "draw_base_instance"):
            self.assertEqual(len(re.findall(r"\b" + name + r"\b", scatter)), 2 if name == "append_count" else 1)
        prefix = compact(block(read(ROOT / "res/shaders/grass_compact_prefix.comp"), "void main()"))
        for assignment in ("accepted_count = total;", "vertex_count = 12u;",
                           "instance_count = min(total, u_max_instances);",
                           "first_vertex = 0u;", "base_instance = 0u;"):
            self.assertIn(assignment, prefix)
        dispatch = compact(block(self.foliage, "bool FoliagePass::dispatch_scatter()"))
        self.assertIn("m_block_scan_ssbo.handle(), NextUse::Storage", dispatch)
        self.assertIn("m_group_offsets_ssbo.handle()}, {m_chunk_ssbo.handle()}", dispatch)
        emit = dispatch.split('group("foliage_emit");', 1)[1]
        self.assertLess(emit.index("scatter_constants[9] = 1;"), emit.index("encoder.dispatch("))
        self.assertIn(".buffers = scatter", emit)
        self.assertIn("NextUse::Indirect", emit)

    def test_csv_schema_preserves_existing_indices_and_appends_dirty_columns(self):
        header = block(self.collector, "void write_csv_header(")
        static_header, phase_header = header.split("    for (std::size_t index", 1)
        encoded = "".join(json.loads(literal) for literal in re.findall(r'"(?:\\.|[^"\\])*"', static_header))
        self.assertEqual(compact("for (std::size_t index" + phase_header),
                         "for (std::size_t index = 0; index < kPhaseCount; ++index) "
                         "out << ',' << phase_name(static_cast<Phase>(index)) << \"_ms\"; "
                         'out << ",dirty_columns,water_selection_ms," '
                         '"water_seed_inputs_ms,water_initialization_ms,water_sim_ms,water_seam_ms," '
                         '"water_bookkeeping_ms,water_precomputed_columns,water_fallback_columns," '
                         '"water_stale_columns,worker_dispatched,worker_completed,worker_stale_rejected," '
                         '"worker_queue_age_frames,foliage_other_ms\\n";')
        self.assertEqual(encoded.rstrip("\n").split(","), [
            "frame", "frame_ms", "sim_ms", "stream_ms", "render_ms", "present_ms",
            "foliage_ms", "scatter_ms", "rebake_ms", "poll_ms", "menu_ms", "ui_ms", "other_ms",
            "signature_ms", "sort_ms", "surface_ms", "repack_ms", "hash_ms", "upload_ms",
            "palette_scratch_ms", "dispatch_ms", "cpu_fallback_ms", "rebuild_calls", "reason_mask",
            "admitted_columns", "surface_misses", "deferred_columns", "copied_bytes", "hashed_bytes",
            "uploaded_bytes", "scratch_bytes", "backlog", "path", "fallback", "instance_capacity",
            "generated_count", "count_generation",
            "terrain_work_ms", "terrain_overshoot_ms", "terrain_attempts", "terrain_adopted",
            "terrain_work_bytes", "terrain_byte_overshoot", "terrain_pending", "water_work_ms",
            "water_overshoot_ms", "water_attempts", "water_adopted", "water_work_bytes",
            "water_byte_overshoot", "water_pending",
        ])
        phase_names = re.findall(r'"([a-z_]+)"', block(self.collector, "kPhaseNames"))
        self.assertEqual(len(encoded.split(",")), 51)
        self.assertEqual(phase_names, [
            "ui_update", "ui_render", "ui_filters", "menu_scene", "preview_adoption",
            "document_load", "texture_load", "shader_load", "shader_first_use",
            "world_create_callback", "world_load_callback",
        ])
        water_columns = ["water_selection_ms", "water_seed_inputs_ms", "water_initialization_ms",
                         "water_sim_ms", "water_seam_ms", "water_bookkeeping_ms",
                         "water_precomputed_columns", "water_fallback_columns", "water_stale_columns"]
        worker_columns = ["worker_dispatched", "worker_completed",
                          "worker_stale_rejected", "worker_queue_age_frames"]
        columns = encoded.split(",") + [name + "_ms" for name in phase_names] + ["dirty_columns"] + water_columns + worker_columns + ["foliage_other_ms"]
        self.assertEqual(len(columns), 77)
        self.assertEqual(columns[62], "dirty_columns")
        self.assertEqual(columns[63:72], water_columns)
        self.assertEqual(columns[72:76], worker_columns)
        documentation = read(ROOT / "docs/render-benchmark.md")
        self.assertIn("The CSV has 77 fields.", documentation)
        phase_table = documentation.split("| Column | Work measured |", 1)[1].split("\n\n", 1)[0]
        phase_columns = re.findall(r"^\| `([a-z_]+)` \|", phase_table, re.M)
        self.assertEqual(phase_columns, [name + "_ms" for name in phase_names])
        documented = []
        for first, last, names in re.findall(r"^\| (\d+)(?:–(\d+))? \| (.*?) \|$",
                                              documentation, re.M):
            self.assertEqual(int(first), len(documented))
            if first == "51":
                self.assertEqual(last, "61")
                names = phase_columns
            else:
                names = re.findall(r"`([a-z_]+)`", names)
            self.assertEqual(len(names), int(last or first) - int(first) + 1)
            documented.extend(names)
        self.assertIn("| 62 | `dirty_columns` |", documentation)
        self.assertEqual(documented, columns)
        row = compact(block(self.collector, "bool write_csv_row("))
        self.assertIn("if (count_known) out << generated_count; out << ','; "
                      "if (count_known) out << count_generation;", row)
        self.assertTrue(row.endswith("for (const double value : phases.milliseconds()) "
                                    "out << ',' << value; "
                                    "out << ',' << foliage.dirty_columns; "
                                    "out << ',' << water.selection_ms << ',' << water.seed_inputs_ms << ',' "
                                    "<< water.initialization_ms << ',' << water.sim_ms << ',' << water.seam_ms << ',' "
                                    "<< water.bookkeeping_ms << ',' << water.precomputed_columns << ',' << water.fallback_columns "
                                    "<< ',' << water.stale_columns; "
                                    "out << ',' << foliage.worker_dispatched << ',' << foliage.worker_completed << ',' "
                                    "<< foliage.worker_stale_rejected << ',' << foliage.worker_queue_age_frames << ',' "
                                    "<< foliage.other(buckets.foliage) << '\\n'; "
                                    "return out.good();"))
        self.assertEqual(row.count("foliage.dirty_columns"), 1)

    def test_camera_transition_fixture_starts_with_an_attributed_baseline(self):
        native = read(ROOT / "test/rendering/foliage_rebuild_test.cpp")
        transition = compact(block(native, "TEST_F(FoliageRebuildTest, "
                                   "CameraReorderUploadsMetadataOnceAndPrefixReplacesEveryCommandWord)"))
        baseline, movement = transition.split("for (const glm::vec3 camera :", 1)
        self.assertIn("const auto initial = RebuildAttributed(reused.pass(), chunks, 1);", baseline)
        self.assertIn("EXPECT_EQ(initial.reasons, Attribution::Initial);", baseline)
        self.assertNotIn("Rebuild(reused.pass(), chunks, 1);", baseline)
        self.assertIn("glm::vec3{kCamera.x + 32, kCamera.y, kCamera.z}, kCamera", movement)
        self.assertIn("RebuildAttributed(reused.pass(), chunks, ++frame, camera)", movement)
        self.assertIn("EXPECT_EQ(work.reasons, Attribution::CameraCell);", movement)
        self.assertIn("for (const bool gpu : {false, true})", movement)
        self.assertIn("Rebuild(fresh.pass(), chunks, frame, camera);", movement)

    def test_legacy_hash_oracle_uses_the_callers_camera_and_preserves_the_default(self):
        rebuild = read(ROOT / "test/rendering/foliage_rebuild_test.cpp")
        self.assertIn('#include "foliage_rebuild_fixture.h"', rebuild)
        native = read(ROOT / "test/rendering/foliage_rebuild_fixture.h")
        for counter in ("uploaded_bytes", "uploads", "surface_upload_bytes", "surface_uploads"):
            self.assertIn(f"mutable std::size_t {counter} = 0;", rebuild)
        self.assertRegex(compact(native), r"LegacyUploadedHash\(const FoliagePass& pass, "
                         r"std::size_t count, const glm::vec3& camera = kCamera\)")
        oracle = compact(block(native, "static std::uint64_t LegacyUploadedHash("))
        self.assertIn("{camera.x, camera.z, pass.density_scale(), pass.fade_end_m(), total_weight}",
                      oracle)
        self.assertNotIn("kCamera", oracle)
        transition = compact(block(rebuild, "TEST_F(FoliageRebuildTest, "
                                   "CameraReorderUploadsMetadataOnceAndPrefixReplacesEveryCommandWord)"))
        self.assertIn("EXPECT_EQ(hash, LegacyUploadedHash(reused.pass(), chunks.size(), camera));",
                      transition)

    def test_csv_nullable_counts_precede_both_complete_upload_lanes(self):
        writer = compact(block(self.collector, "bool write_csv_row("))
        self.assertIn("if (count_known) out << generated_count; out << ','; "
                      "if (count_known) out << count_generation;", writer)
        self.assertLess(writer.index("if (count_known)"), writer.index("append_uploads("))
        self.assertIn("append_uploads(uploads.terrain, uploads.terrain_pending); "
                      "append_uploads(uploads.water, uploads.water_pending); "
                      "for (const double value : phases.milliseconds()) out << ',' << value; "
                      "out << ',' << foliage.dirty_columns;",
                      writer)
        append = compact(block(writer, "const auto append_uploads ="))
        self.assertEqual(append, "out << ',' << work.elapsed_ms << ',' << work.overshoot_ms "
                         "<< ',' << work.attempts << ',' << work.adopted << ',' << work.bytes "
                         "<< ',' << work.byte_overshoot << ',' << pending;")

    def test_deterministic_work_gates_are_registered_on_standard_targets(self):
        cmake = read(ROOT / "test/CMakeLists.txt")
        for target, source in (
            ("common_tests", "common/DeterministicWorkBudget_test.cpp"),
            ("pass_context_test", "rendering/foliage_rebuild_test.cpp"),
            ("pass_context_test", "rendering/foliage_invalidation_test.cpp"),
            ("foliage_ground_work_test", "rendering/foliage_ground_work_test.cpp"),
        ):
            sources = re.search(r"add_executable\(" + target + r"\s+(.*?)^\)",
                                cmake, re.S | re.M)
            self.assertIsNotNone(sources)
            self.assertIn(source, sources.group(1))
            roster = re.search(r"set\(LUMINUMBRA_GTEST_TARGETS\s+(.*?)^\)",
                               cmake, re.S | re.M)
            self.assertIsNotNone(roster)
            self.assertIn(target, roster.group(1).split())
        native = read(ROOT / "test/common/DeterministicWorkBudget_test.cpp")
        for name in ("EveryPinnedLimitRejectsAnInjectedExcess",
                     "IdleRejectsOneUploadByteAndOneHashByteIndependently",
                     "TerrainAndWaterUploadWorkAndProgressStayPinned",
                     "LiveSubsystemMovementEditAndDrainStayBounded"):
            self.assertIn("TEST(DeterministicWorkBudget, " + name + ")", native)
        for name in ("DeterministicWorkBudgetMovementEditDrainAndIdle",
                     "OutdatedRevisionReadbackIsDiscardedBeforeAdoption"):
            self.assertIn("TEST_F(FoliageRebuildTest, " + name + ")",
                          read(ROOT / "test/rendering/foliage_rebuild_test.cpp"))

    def test_reviewed_work_budget_data_has_integer_units_and_exact_idle_zero(self):
        data = json.loads(read(ROOT / "test/fixtures/deterministic-work-budgets.json"))
        self.assertEqual(data["schema"], "luminumbra.deterministic_work_budgets.v1")
        self.assertEqual(set(data["limits"]),
                         {"idle", "foliage", "simulation", "terrain_upload", "water_upload",
                          "worldgen_sampling", "session_digest", "regional_seed_staging"})
        for limits in data["limits"].values():
            self.assertTrue(limits)
            for name, limit in limits.items():
                self.assertIs(type(limit), int)
                self.assertGreaterEqual(limit, 0)
                self.assertLess(limit, 2**64 - 1)
                self.assertNotRegex(name, r"(?i)ms|time|seconds|fps")
        self.assertEqual(data["limits"]["idle"]["uploaded_bytes"], 0)
        self.assertEqual(data["limits"]["idle"]["hashed_bytes"], 0)
        self.assertTrue(all(value == 0 for value in data["limits"]["idle"].values()))

    def test_recorder_finalization_failure_reaches_shutdown_error_path(self):
        finish = compact(block(self.collector, "bool FrameRecorder::finish()"))
        self.assertIn("return finalize_csv(m_out);", finish)
        failure = compact(block(self.main, "if (!frame_recorder.finish())"))
        self.assertIn('LUMINUMBRA_CORE_ERROR("Frame attribution CSV finalization failed");', failure)
        self.assertIn("if (exit_code == 0) exit_code = 1;", failure)
        self.assertLess(self.main.index("if (!frame_recorder.finish())"),
                        self.main.index('trace_shutdown("query_cleanup_started")'))
        self.assertIn("return exit_code;", self.main)


    def test_owner_and_river_seed_paths_share_checked_heightmap_sampling(self):
        water = read(ROOT / "src/luminumbra_common/systems/WaterSystem.cpp")
        for function in ("initialize_water_chunks", "seed_chunk_water"):
            with self.subTest(function=function):
                body = compact(block(water, f"void WaterSystem::{function}("))
                self.assertEqual(body.count("SampleWaterSeedHeightmap("), 1)
                self.assertNotIn("cp->heightmap_data[", body)

    def test_live_seed_misses_reach_one_terrain_batch_without_rebuilding_worker_payloads(self):
        water = read(ROOT / "src/luminumbra_common/systems/WaterSystem.cpp")
        consume = compact(block(water, "WaterSystem::prepare_high_water_seed_inputs("))
        self.assertNotIn("ComputeWaterSeedInputs(", consume)
        self.assertNotIn("make_shared<HighWaterSeedInputs>", consume)
        self.assertIn("++m_seed_attribution.fallback_columns; inputs.reset();", consume)
        seed = block(water, "void WaterSystem::seed_chunk_water(")
        fallback = block(seed, "if (!inputs && !have_terrain)")
        self.assertEqual(fallback.count("ComputeShapedHeightsAtPositions("), 1)
        self.assertNotIn("GetTerrainHeightAt(", seed)

    def test_boot_seed_preparation_is_bounded_owned_and_owner_published(self):
        water = read(ROOT / "src/luminumbra_common/systems/WaterSystem.cpp")
        boot = compact(block(water, "void WaterSystem::initialize_water_chunks("))
        self.assertIn("kBootSeedBatch = 64", boot)
        self.assertIn("m_boot_settle_mode && m_job_system", boot)
        self.assertIn("std::min(kBootSeedBatch, pending.size() - begin)", boot)
        self.assertIn("pending.subspan(begin, count)", boot)
        self.assertIn("prepare_high_water_seed_inputs(to_init)", boot)
        self.assertIn("[task = std::move(task)] { task->compute(); }", boot)
        self.assertLess(boot.index("dispatch_batch(jobs)"), boot.index("wait(handle)"))
        self.assertLess(boot.index("jobs.clear()"), boot.index("wait(handle)"))
        self.assertLess(boot.index("fence->load(std::memory_order_acquire)"),
                        boot.index("seed_chunk_water("))
        self.assertLess(boot.index("inputs->ready_for(m_sim_resolution)"),
                        boot.index("seed_chunk_water("))
        task = compact(block(water, "struct BootWaterSeedTask"))
        self.assertIn("std::shared_ptr<const SHIELD_WorldSystem> sampler", task)
        self.assertNotRegex(task, r"Chunk\s*[*&]|WaterSystem\s*[*&]|\[this")
        self.assertNotIn("seed_chunk_water", task)
        release = compact(block(water, "~BootWaterSeedTask()"))
        self.assertLess(release.index("inputs.reset()"), release.index("memory_order_release"))
        self.assertLess(release.index("sampler.reset()"), release.index("memory_order_release"))
        world = read(ROOT / "src/luminumbra_common/systems/SHIELD_WorldSystem.cpp")
        capture = compact(block(world, "SHIELD_WorldSystem::capture_water_seed_sampler() const"))
        self.assertIn("acquire_worldgen_sample_scope()", capture)
        self.assertIn("new SHIELD_WorldSystem(*this, WaterSeedSamplerTag{})", capture)
        constructor = compact(block(world, "SHIELD_WorldSystem::SHIELD_WorldSystem("
                                    "const SHIELD_WorldSystem& source"))
        self.assertIn("m_hydro_cache = source.m_hydro_cache", constructor)
        self.assertIn("m_job_system(nullptr)", world)
        self.assertIn("m_params(source.m_params)", world)
        self.assertIn("m_seed(source.m_seed)", world)
        for node in ("terrain", "cave", "spaghetti", "worley", "island_mask",
                     "continentalness", "erosion", "peaks", "warp", "temperature",
                     "humidity", "river"):
            self.assertIn(f"m_{node}_generator(source.m_{node}_generator)", world)

        cmake = read(ROOT / "test/CMakeLists.txt")
        common = re.search(r"add_executable\(common_tests\s+(.*?)^\)", cmake, re.S | re.M)
        self.assertIsNotNone(common)
        self.assertIn("common/WaterSeedInputs_test.cpp", common.group(1))
        native = read(ROOT / "test/common/WaterSeedInputs_test.cpp")
        for name in ("BootMediumAndHighFallbackQueueBoundedInputsBeforeOwnerPublication",
                     "BootMixedReadyStaleAndLateInputsKeepSerialHashTrajectory",
                     "RejectedBootDispatchUsesOwnedInputsAndPausedBootDoesNothing",
                     "DetachedSamplerSurvivesSourceResetPrefetchAndDestruction",
                     "BoundedSamplerRefusesUnsupportedResolutionAndPartialTerrain",
                     "RejectedResolutionBootAndLiveKeepConfiguredGridAndInlineHash",
                     "UnpublishedPartialAndWrongResolutionInputsFallBackInBootAndLive",
                     "LakeDisabledBootAndLiveRetireInputsAndKeepInlineHash",
                     "InvalidSessionResolutionsLeaveTheConfiguredGridUnchanged",
                     "SavedUltraChunkRestoresAndMigratesWithoutSelectingUltraSession",
                     "BootSurfaceAndGenerationJobsRespectPresetAndResolutionEligibility",
                     "ReadinessRequiresPublishedSupportedAndMatchingResolution"):
            self.assertIn("TEST(WaterSeedInputs, " + name + ")", native)

    def test_existing_worker_seed_coverage_keeps_dispatch_and_publication_boundaries(self):
        world = read(ROOT / "src/luminumbra_common/systems/SHIELD_WorldSystem.cpp")
        mesh_source = block(world, "SHIELD_WorldSystem::dispatch_meshing_jobs(")
        mesh = compact(mesh_source)
        request = "const auto seed_inputs = request_water_seed_inputs(*chunk);"
        self.assertIn(request, mesh)
        self.assertLess(mesh.index("mesh_batch.chunks.push_back("), mesh.index(request))
        self.assertLess(mesh.index(request), mesh.index("lane_jobs.emplace_back("))
        worker = compact(block(mesh_source, "lane_jobs.emplace_back("))
        compute = "ComputeHighWaterSeedColumn( *seed_inputs, scratch.get_coords(), WaterSeedSite::MeshingScratch);"
        self.assertIn(compute, worker)
        self.assertLess(worker.index("acquire_worldgen_sample_scope()"), worker.index(compute))
        self.assertNotIn("request_water_seed_inputs", worker)
        self.assertNotIn("seed_chunk_water", worker)
        reader_source = block(world, "SHIELD_WorldSystem::read_committed_chunk(")
        reader = compact(reader_source)
        self.assertEqual(reader.count("RunWorkerBoundary("), 1)
        worker_source = block(reader_source, "RunWorkerBoundary(")
        worker = compact(worker_source)
        self.assertLess(worker.index("chunk->get_coords() != coords"),
                        worker.index("if (prepare_water)"))
        preparation = compact(block(worker_source, "if (prepare_water)"))
        self.assertLess(preparation.index("stage_water_seed_inputs({})"),
                        preparation.index("request_water_seed_inputs(*chunk)"))
        self.assertIn("ComputeHighWaterSeedColumn(*inputs, coords, WaterSeedSite::DurableLoad);", preparation)
        restore = compact(block(world, "bool SHIELD_WorldSystem::restore_authoritative_chunk("))
        self.assertIn("read_committed_chunk(coords, true)", restore)
        self.assertLess(restore.index("take_water_seed_inputs()"),
                        restore.index("adopt_streamed_chunk(chunk)"))
        self.assertLess(restore.index("adopt_streamed_chunk(chunk)"),
                        restore.index("stage_water_seed_inputs(std::move(seed_inputs))"))
        adoption = compact(block(world, "bool SHIELD_WorldSystem::adopt_streamed_chunk("))
        self.assertIn("chunk->stage_water_seed_inputs({});", adoption)
        # Hash/collision/admission inspection keeps the non-preparing default.
        self.assertEqual(world.count("read_committed_chunk(coords, true)"), 1)
        native = read(ROOT / "test/common/WaterSeedInputs_test.cpp")
        for name in ("ExistingMeshWorkersPrepareEditRestoreCrossingAndGenerationKeys",
                     "ExistingCommittedReadWorkerPreparesColdRestoreAndHydroCrossing",
                     "MeshPreparationRetainsReadyInputsAndReplacesInvalidRequests",
                     "CommittedReadPreparationRespectsWaterAndPresetEligibility",
                     "CommittedReadPreparationRefusesInvalidPayloadsBeforeSamplingOrAdoption"):
            self.assertIn("TEST(WaterSeedInputs, " + name + ")", native)
        consumer = compact(block(native, "void ExpectPreparedConsumption("))
        for proof in ("precomputed_columns, 1u", "fallback_columns, 0u", "stale_columns, 0u",
                      "std::bit_cast<std::uint32_t>", "same_water_state(*reference)",
                      "SerializeChunkRecordPayloadJson(*reference)"):
            self.assertIn(proof, consumer)

    def test_water_seed_inputs_require_supported_preset_and_matching_publication(self):
        header = read(ROOT / "src/luminumbra_common/core/WaterSeedInputs.h")
        self.assertIn("static constexpr bool supports_resolution(", header)
        self.assertIn("bool ready_for(", header)
        types = read(ROOT / "include/luminumbra/core/Types.h")
        constants = {name: int(re.search(r"\b" + name + r"\s*=\s*(\d+)", text).group(1))
                     for name, text in (("kResolution", header), ("CHUNK_SIZE_X", types),
                                        ("CHUNK_SIZE_Z", types))}
        supported = compact(block(header, "static constexpr bool supports_resolution("))
        supported = re.fullmatch(r"return (.*);", supported).group(1)
        readiness = compact(block(header, "bool ready_for("))
        readiness = re.fullmatch(r"return (.*);", readiness).group(1)
        readiness = readiness.replace("supports_resolution(cells_per_side)", "supported")
        readiness = readiness.replace("ready.load(std::memory_order_acquire)", "published")
        for requested in (-1, 0, 1, 2, 3, 4, 8, 16, 17, 32, 2**31 - 1):
            accepts = cpp_expression(supported, cells_per_side=requested, **constants)
            self.assertEqual(accepts, requested in (2, 4, 8, 16))
            for published in (False, True):
                for resolution in (0, 2, 4, 8, 16, 32):
                    self.assertEqual(
                        cpp_expression(readiness, supported=accepts, published=published,
                                       resolution=resolution, cells_per_side=requested,
                                       true=True, false=False),
                        accepts and published and resolution == requested,
                    )
        # The empty default span is outside the function body.
        compute = compact(block(header.replace("std::span<const float> terrain = {}",
                                               "std::span<const float> terrain"),
                                "void ComputeWaterSeedInputs("))
        self.assertIn("if (!HighWaterSeedInputs::supports_resolution(resolution)) return;", compute)
        self.assertIn("if (!terrain.empty() && terrain.size() != cells) return;", compute)
        self.assertLess(compute.index("inputs.resolution = resolution;"),
                        compute.index("inputs.ready.store(true, std::memory_order_release);"))

        water = read(ROOT / "src/luminumbra_common/systems/WaterSystem.cpp")
        boot = compact(block(water, "void WaterSystem::initialize_water_chunks("))
        eligibility = re.search(r"const bool use_seed_inputs = (.*?);", boot).group(1)
        eligibility = eligibility.replace(
            "HighWaterSeedInputs::supports_resolution(m_sim_resolution)", "supported")
        for accepts in (False, True):
            for lakes in (False, True):
                self.assertEqual(
                    cpp_expression(eligibility, supported=accepts,
                                   **{"m_shield_system->get_params().lakes_enabled": lakes}),
                    accepts and lakes,
                )
        self.assertIn("const bool parallel_boot = use_seed_inputs && "
                      "m_boot_settle_mode && m_job_system;", boot)
        self.assertIn("auto high_seed_inputs = use_seed_inputs ? "
                      "prepare_high_water_seed_inputs(to_init) : "
                      "std::vector<std::shared_ptr<HighWaterSeedInputs>>{};", boot)
        parallel = compact(block(water, "if (parallel_boot)"))
        self.assertIn("std::make_shared<HighWaterSeedInputs>()", parallel)
        self.assertIn("ComputeWaterSeedInputs(*inputs,", parallel)
        self.assertIn("if (!use_seed_inputs || m_sim_resolution != "
                      "HighWaterSeedInputs::kResolution) "
                      "to_init[i]->stage_water_seed_inputs({});", boot)
        self.assertIn("seed_chunk_water(to_init[i], terrain_seed[i], "
                      "inputs && inputs->ready_for(m_sim_resolution) ? inputs : nullptr);", boot)
        live = compact(block(water, "WaterSystem::prepare_high_water_seed_inputs("))
        self.assertIn("if (inputs && inputs->ready_for(m_sim_resolution))", live)
        consumer = compact(block(water, "void WaterSystem::seed_chunk_water("))
        guard = "if (inputs && !inputs->ready_for(initial_resolution)) inputs = nullptr;"
        self.assertIn(guard, consumer)
        self.assertLess(consumer.index(guard), consumer.index("inputs->rest[cell]"))
        self.assertLess(consumer.index(guard), consumer.index("inputs->terrain[cell]"))
        world = read(ROOT / "src/luminumbra_common/systems/SHIELD_WorldSystem.cpp")
        request = compact(block(world, "SHIELD_WorldSystem::request_water_seed_inputs("))
        self.assertIn("!m_params.lakes_enabled", request)
        self.assertIn("m_water_system->sim_resolution() != HighWaterSeedInputs::kResolution", request)
        self.assertLess(request.index("return {};"),
                        request.index("std::make_shared<HighWaterSeedInputs>()"))

        native = read(ROOT / "test/common/WaterSeedInputs_test.cpp")
        regression = compact(block(native, "TEST(WaterSeedInputs, "
                                   "RejectedResolutionBootAndLiveKeepConfiguredGridAndInlineHash)"))
        self.assertIn("for (const int resolution : {2, 4, 8, 16})", regression)
        self.assertIn("for (const bool boot : {false, true})", regression)
        self.assertIn("accelerated.water().SetBootSettleMode(boot);", regression)
        self.assertIn("accelerated.water().SetSimResolution(32);", regression)
        self.assertIn("inputs->resolution = 32;", regression)
        for fixture in ("accelerated", "inline_path"):
            self.assertIn(f"{fixture}.water().SetSimResolution(resolution);", regression)
            self.assertIn(f"ASSERT_EQ({fixture}.water().sim_resolution(), resolution);", regression)
            self.assertIn(f"ExpectInlineSeed({fixture}, resolution);", regression)
        self.assertIn("ExpectSameWater(accelerated, inline_path);", regression)
        oracle = compact(block(native, "void ExpectInlineSeed("))
        self.assertIn("EXPECT_EQ(fixture.world().debug_water_state_hash().hash, expected_hash);", oracle)

    def test_water_resolution_setter_retains_integral_cell_contract(self):
        water = read(ROOT / "src/luminumbra_common/systems/WaterSystem.cpp")
        setter = block(water, "void WaterSystem::SetSimResolution(")
        # Pin the complete mutation/refusal path, including short circuiting before
        # modulo zero. This is the original contract for every possible int value.
        self.assertEqual(compact(re.sub(r"//[^\n]*", "", setter)),
                         "if (cells_per_side <= 1 || CHUNK_SIZE_X % cells_per_side != 0 || "
                         "CHUNK_SIZE_Z % cells_per_side != 0) { return; } "
                         "m_sim_resolution = cells_per_side;")
        refusal = re.search(r"if \((.*?)\) \{", compact(setter)).group(1)
        types = read(ROOT / "include/luminumbra/core/Types.h")
        constants = {name: int(re.search(r"\b" + name + r"\s*=\s*(\d+)", types).group(1))
                     for name in ("CHUNK_SIZE_X", "CHUNK_SIZE_Z")}
        for requested in (-(2**31), -1, *range(66), 2**31 - 1):
            for configured in (2, 4, 8, 16):
                rejected = cpp_expression(refusal, cells_per_side=requested, **constants)
                actual = configured if rejected else requested
                self.assertEqual(actual, requested if requested in (2, 4, 8, 16) else configured)

    def test_water_seed_defensive_predicates_directly_refuse_unreachable_grids(self):
        # Use the existing scalar production-expression seam: no setter bypass or
        # runtime route to an unsupported session grid is needed. This evaluates
        # the actual consumer guard, independently of upstream input filtering.
        header = read(ROOT / "src/luminumbra_common/core/WaterSeedInputs.h")
        types = read(ROOT / "include/luminumbra/core/Types.h")
        constants = {name: int(re.search(r"\b" + name + r"\s*=\s*(\d+)", text).group(1))
                     for name, text in (("kResolution", header), ("CHUNK_SIZE_X", types),
                                        ("CHUNK_SIZE_Z", types))}
        supported = re.fullmatch(r"return (.*);", compact(block(
            header, "static constexpr bool supports_resolution("))).group(1)
        readiness = re.fullmatch(r"return (.*);", compact(block(
            header, "bool ready_for("))).group(1)
        readiness = readiness.replace("supports_resolution(cells_per_side)", "supported")
        readiness = readiness.replace("ready.load(std::memory_order_acquire)", "published")
        water = read(ROOT / "src/luminumbra_common/systems/WaterSystem.cpp")
        initialize = compact(block(water, "void WaterSystem::initialize_water_chunks("))
        eligibility = re.search(r"const bool use_seed_inputs = (.*?);", initialize).group(1)
        eligibility = eligibility.replace(
            "HighWaterSeedInputs::supports_resolution(m_sim_resolution)", "supported")
        consumer = compact(block(water, "void WaterSystem::seed_chunk_water("))
        guard_match = re.search(r"if \((.*?)\) inputs = nullptr;", consumer)
        self.assertIsNotNone(guard_match, "consumer must independently reject invalid payloads")
        guard = guard_match.group(1)
        guard = guard.replace("inputs->ready_for(initial_resolution)", "ready_for")
        # Both payload reads must remain behind the guard.
        for field in ("rest", "terrain"):
            self.assertLess(consumer.index("inputs = nullptr;"),
                            consumer.index(f"inputs->{field}[cell]"))
        for requested in (-(2**31), -1, 0, 1, 2, 3, 4, 8, 16, 17, 32, 2**31 - 1):
            accepts = cpp_expression(supported, cells_per_side=requested, **constants)
            for lakes in (False, True):
                eligible = cpp_expression(
                    eligibility, supported=accepts, true=True, false=False,
                    **{"m_shield_system->get_params().lakes_enabled": lakes})
                self.assertEqual(eligible, lakes and requested in (2, 4, 8, 16))
            for present in (False, True):
                for published in (False, True):
                    # Zero metadata covers partial/uncomputed and unknown payloads;
                    # the other values cover matching and mismatched publications.
                    for resolution in (0, 2, 4, 8, 16, 32):
                        ready = cpp_expression(
                            readiness, supported=accepts, published=published,
                            resolution=resolution, cells_per_side=requested, true=True, false=False)
                        discarded = cpp_expression(guard, inputs=present, ready_for=ready,
                                                   true=True, false=False)
                        consumes = present and not discarded
                        self.assertEqual(consumes, present and published and
                                         requested in (2, 4, 8, 16) and resolution == requested)


class SkySunProjectionWiring(unittest.TestCase):
    def test_capture_projects_the_resolved_rendered_direction(self):
        source = read(CLIENT / "core/ScenarioRunnerCapture.cpp")
        projection = re.search(r"const bool sun_on_screen = ProjectDirectionToScreen\((.*?);",
                               source, re.S)
        self.assertIsNotNone(projection)
        self.assertIn("-renderPipeline.sun_direction()", projection[1])
        self.assertNotIn("TowardSunDirection(", projection[1])
        sky_pass = read(CLIENT / "rendering/passes/SkyboxPass.cpp")
        self.assertIn("const glm::vec3 toward_sun = -ctx.sun.direction;", sky_pass)
        self.assertIn('setVec3("u_sunDirection", toward_sun)', sky_pass)
        self.assertIn('setFloat("u_sunCosZenith", toward_sun.y)', compact(sky_pass))
        aiming = block(read(CLIENT / "core/scenarios/SkyboxVisual.cpp"),
                       "Luminumbra::Vec3 TowardSunDirection(")
        self.assertIn("ComputeSunGeometry(time_of_day, 0.0f)", aiming)
        self.assertNotIn("std::sin", aiming)
        self.assertNotIn("std::cos", aiming)


class CloudRenderingWiring(unittest.TestCase):
    """Exercise scalar shader policy and its shipping pass bindings without GL."""

    @staticmethod
    def scalar(expression, **values):
        def smoothstep(lo, hi, value):
            t = max(0.0, min(1.0, (value - lo) / (hi - lo)))
            return t * t * (3.0 - 2.0 * t)

        tree = ast.parse(compact(expression), mode="eval")
        allowed = (ast.Expression, ast.Call, ast.Name, ast.Load, ast.Constant,
                   ast.BinOp, ast.Add, ast.Sub, ast.Mult, ast.Div, ast.UnaryOp, ast.USub)
        if any(not isinstance(node, allowed) for node in ast.walk(tree)):
            raise AssertionError("Unsupported cloud scalar expression")
        values.update(smoothstep=smoothstep, mix=lambda a, b, t: a * (1.0 - t) + b * t)
        return eval(compile(tree, "<cloud scalar>", "eval"), {"__builtins__": {}}, values)

    def test_cloud_horizon_is_continuous_for_clear_and_storm(self):
        source = read(ROOT / "res/shaders/skybox.frag")
        fade = block(source, "float cloudHorizonFade(")
        expression = re.search(r"return (.*?);", fade, re.S).group(1)
        march = block(source, "vec3 renderClouds(")
        self.assertNotIn("if (viewDir.y <= 0.0) return baseColor;", march)
        self.assertIn("float elevation = abs(viewDir.y);", march)
        self.assertIn("cloudHorizonFade(elevation, structureWeight)", march)
        self.assertIn("smoothstep(0.0, 60.0, insideDepth)", march)
        for structure in (0.0, 0.5, 1.0):
            def sample(elevation):
                return self.scalar(expression, elevation=elevation, structureWeight=structure)
            self.assertEqual(sample(-0.01), 0.0)
            self.assertEqual(sample(0.0), 0.0)
            self.assertLess(sample(0.00001), 1e-6)
            self.assertLess(abs(sample(0.020001) - sample(0.019999)), 0.0001)
            self.assertEqual(sample(1.0), 1.0)

    def test_cloud_intersection_clips_both_signed_plane_hits_to_the_forward_ray(self):
        march = compact(block(read(ROOT / "res/shaders/skybox.frag"), "vec3 renderClouds("))
        self.assertIn("float toBase = cloudSlabBottom() - u_cloudEye.y;", march)
        self.assertIn("float toTop = cloudSlabTop() - u_cloudEye.y;", march)
        self.assertIn("float insideDepth = min(-toBase, toTop);", march)
        self.assertIn("if (elevation < 1e-6) { if (insideDepth <= 0.0) return baseColor;", march)
        self.assertIn("if (tExit <= tEnter) return baseColor;", march)
        self.assertIn("if (insideDepth > 0.0) tExit = min(tExit, kInsideReach);", march)
        self.assertIn("vec3 p = u_cloudEye + viewDir * t;", march)
        signed = march[march.index("float baseHit ="):]
        expressions = {key: re.search(rf"\b{key} = ([^;]+);", signed).group(1)
                       for key in ("baseHit", "topHit", "tEnter", "tExit")}
        for eye, direction, expected in (
            (500, 1, (400, 820)), (500, -1, None), (900, -1, None),
            (1110, 1, (0, 210)), (1110, -1, (0, 210)),
            (1320, -1, (0, 420)), (1320, 1, None),
            (1500, -.5, (360, 1200)), (1500, 1, None),
        ):
            values = dict(toBase=900 - eye, toTop=1320 - eye, dy=direction, min=min, max=max)
            for key, expression in expressions.items():
                values[key] = self.scalar(expression.replace("viewDir.y", "dy"), **values)
            start, end = values["tEnter"], values["tExit"]
            self.assertEqual((start, end) if end > start else None, expected, (eye, direction))

    def test_one_projected_cloud_field_serves_every_receiver(self):
        shaders = ROOT / "res/shaders"
        renderer = CLIENT / "rendering"
        pipeline = read(renderer / "RenderPipeline.cpp")
        self.assertEqual(pipeline.count("m_lighting_pass->prepare_cloud_shadows("), 1)
        for name in ("foliage", "water"):
            context = block(pipeline, f"RenderContext RenderPipeline::make_{name}_context(")
            self.assertIn("ctx.cloud_field = m_frame_lighting_ctx.cloud_field;", context)
            self.assertIn("ctx.cloud_state = m_cloud_state;", context)
        for file, point in (("lighting_pass", "FragPos"), ("foliage", "fs_in.worldPos"),
                            ("water", "fs_in.world_pos")):
            source = read(shaders / (file + ".frag"))
            self.assertIn('#include "cloud_shadow.glsl"', source)
            self.assertEqual(source.count(f"cloudShadow({point})"), 1)
            self.assertNotIn("cloud_fbm", source)
        field = read(shaders / "cloud_shadow.glsl")
        self.assertEqual(field.count("textureLod(u_cloudField,"), 1)
        self.assertNotIn("noise", field)
        for file in ("LightingPass", "WaterPass"):
            source = read(renderer / "passes" / (file + ".cpp"))
            self.assertIn('"u_cloudField", ctx.cloud_field.texture', source)
            self.assertIn('"u_cloudFieldMap", ctx.cloud_field.map', source)
        for backend in ("gl", "diligent"):
            source = read(renderer / "rhi" / backend / "FoliageDraw.cpp")
            self.assertIn("draw.inputs.cloud_field.texture", source)
            self.assertIn('"u_cloudFieldMap"', source)
        dome = block(read(renderer / "passes/SkyboxPass.cpp"), "void SkyboxPass::execute(")
        self.assertIn('setVec3("u_cloudEye", camera.Position)', dome)
        for unused in ("u_cloudShadowStrength", "u_sunIntensity"):
            self.assertNotIn(unused, dome)
            self.assertNotIn(unused, read(shaders / "skybox.frag"))

    def test_cloud_volume_has_independent_height_and_advects_both_scales(self):
        source = read(ROOT / "res/shaders/skybox.frag")
        noise = compact(block(source, "float cloudNoise3D("))
        self.assertIn("vec3 cell = floor(p)", noise)
        self.assertEqual(noise.count("hash("), 8)
        self.assertEqual(noise.count("f.x)"), 4)
        self.assertEqual(noise.count("f.z)"), 2)
        self.assertIn("return mix(a, b, f.y)", noise)
        density = block(source, "float cloudDensity(")
        self.assertIn("advected = p + vec3(u_cloudScrollOffset.x, 0.0, u_cloudScrollOffset.y)", density)
        self.assertIn("cloudNoise3D(advected * (1.0 / 430.0))", density)
        self.assertIn("cloudNoise3D(advected * (1.0 / 120.0))", density)
        self.assertNotIn("vec2(p.y", density)
        profile = re.search(r"float profile = (.*?);", density, re.S).group(1)
        base = re.search(r"float base = (.*?);", density, re.S).group(1)
        for shape in (0.0, 0.5, 1.0):
            height = self.scalar(base, shape=shape)
            for hf in (-0.1, 0.0, 1.0, 1.1):
                self.assertEqual(self.scalar(profile, base=height, hf=hf), 0.0)
            self.assertGreater(self.scalar(profile, base=height, hf=0.49), 0.99)
        march = compact(block(source, "vec3 renderClouds("))
        self.assertIn("float jitter = hash(gl_FragCoord.xy)", march)
        self.assertIn("float lightDt = (cloudSlabTop() - cloudSlabBottom()) / float(kLightSteps)", march)
        self.assertIn("kSteps = 28", march)
        self.assertIn("kLightSteps = 5", march)

    def test_cloud_opacity_is_applied_once_and_empty_volume_preserves_sky(self):
        source = read(ROOT / "res/shaders/skybox.frag")
        march = compact(block(source, "vec3 renderClouds("))
        self.assertIn("vec3 stepColor = sunTerm + ambient;", march)
        self.assertIn("scatter += transmittance * stepColor * (1.0 - stepExt)", march)
        self.assertIn("vec3 cloudColor = scatter / max(1.0 - transmittance, 1e-4)", march)
        self.assertIn("return mix(baseColor, cloudColor, alpha)", march)
        self.assertIn("float alpha = clamp((1.0 - transmittance) * horizonFade, 0.0, 1.0)", march)

    def test_night_clouds_receive_no_sunlight_or_warm_power_grade(self):
        source = read(ROOT / "res/shaders/skybox.frag")
        march = block(source, "vec3 renderClouds(")
        expression = re.search(r"float sunlight = (.*?);", march, re.S).group(1)
        for elevation in (-1.0, -0.1, -0.08, -0.04, -0.001, 0.0):
            self.assertEqual(self.scalar(expression, u_sunCosZenith=elevation), 0.0)
        for elevation in (0.06, 0.5, 1.0):
            self.assertEqual(self.scalar(expression, u_sunCosZenith=elevation), 1.0)
        self.assertIn("sunTransmittance(u_sunCosZenith) * (2.4 * sunlight)", march)
        self.assertIn("mix(vec3(0.025, 0.028, 0.035), vec3(0.42, 0.47, 0.58), dayFactor)", march)
        self.assertNotIn("cloudColor * 0.12", march)
        self.assertIn("pow(graded, mix(vec3(1.0), vec3(0.9, 0.95, 1.05), dayFactor))", source)

    def test_daylight_lobe_hands_subhorizon_light_to_coloured_twilight(self):
        source = read(ROOT / "res/shaders/skybox.frag")
        main = block(source, "void main()")
        expression = re.search(r"float solarVisibility = (.*?);", main, re.S).group(1)
        for elevation in (-1.0, -0.422618, -0.309017, -0.207912, -0.035):
            self.assertEqual(self.scalar(expression, u_sunCosZenith=elevation), 0.0)
        for elevation in (0.0, 0.1, 1.0):
            self.assertEqual(self.scalar(expression, u_sunCosZenith=elevation), 1.0)
        self.assertIn("vec3 daylightSky;", main)
        self.assertRegex(main, r"if \(u_useSkyLut != 0\) \{\s*"
                               r"daylightSky = sampleSkyView\(viewDir\) \* u_skyExposure;")
        self.assertIn("} else { daylightSky = legacyGradient(viewDir); }", compact(main))
        self.assertEqual(main.count("sampleSkyView("), 1)
        self.assertEqual(main.count("legacyGradient("), 1)
        composition = ("skyColor = (daylightSky * dayFactor * solarVisibility + "
                       "nightFloor * nightFactor) * u_atmosDensity;")
        self.assertEqual(main.count(composition), 1)
        self.assertIn("} vec3 nightFloor = nightSkyFloor(viewDir); " + composition,
                      compact(main))
        self.assertEqual(main.count("skyColor += twilightGlow(viewDir) * nightFactor * "
                                    "u_atmosDensity;"), 1)
        gradient = block(source, "vec3 legacyGradient(vec3 viewDir)")
        self.assertNotIn("nightTop", gradient)
        self.assertNotIn("nightBottom", gradient)
        self.assertIn("(sunMask + sunCorona + sunCore * 2.2) * solarVisibility", main)
        clouds = block(source, "vec3 renderClouds(")
        self.assertIn("dayFactor * sunlight", clouds)
        self.assertIn("twilightGlow(viewDir) * (1.0 - dayFactor) * twilightLightWeight", clouds)
        expression = re.search(r"float twilightLightWeight = (.*?);", clouds, re.S).group(1)
        for coverage in (0.0, 0.1, 0.3, 0.5, 0.8, 0.9, 1.0):
            weight = self.scalar(expression, u_cloudCoverageAmount=coverage)
            self.assertGreaterEqual(weight, 0.6)
            self.assertLessEqual(weight, 1.0)
            if coverage >= 0.8:
                self.assertEqual(weight, 1.0)

    def test_taau_sky_bypass_precedes_history_and_sharpen_in_live_and_replay(self):
        shader = read(ROOT / "res/shaders/taau_resolve.frag")
        main = block(shader, "void main()")
        early = block(main, "if (u_history_valid == 0 || skyDepth <= 0.0)")
        self.assertIn("float domeMask = texelFetch(u_current, texel, 0).a;", main)
        self.assertIn("FragColor = vec4(curr, domeMask)", early)
        self.assertIn("return;", early)
        depth_write = main.index("HistoryDepth = texelFetch(u_sceneDepth, surface, 0).r;")
        self.assertLess(depth_write, main.index("if (u_masked != 0)"))
        self.assertLess(depth_write, main.index(early))
        self.assertLess(main.index(early), main.index("texelFetch(u_historyDepth"))
        self.assertLess(main.index("texelFetch(u_historyDepth"), main.index("texture(u_history,"))
        self.assertLess(main.index("texture(u_sceneDepth"), main.index("vec3 mean"))
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        context = compact(block(pipeline, "RenderContext RenderPipeline::make_taau_context()"))
        self.assertIn("m_scene.populate_fullscreen(ctx);", context)
        storage = read(CLIENT / "rendering/rhi/gl/SceneStorage.cpp")
        self.assertIn('registry_.texture("gbuffer_depth")',
                      block(storage, "FullscreenInputs SceneStorage::fullscreen()"))
        stage = block(pipeline, "void RenderPipeline::execute_stage_taau_resolve(")
        self.assertIn("make_taau_context()", stage)
        self.assertIn("m_far_world_paired ? &m_far_world_pair_taau : nullptr", stage)
        self.assertIn("ctx.prev_view_proj = m_prev_view_proj;", context)
        execute = block(read(CLIENT / "rendering/passes/TaauPass.cpp"), "void TaauPass::execute(")
        self.assertIn("const auto& [scene, depth, quad] = inputs.shared", execute)
        bindings = compact(block(execute, "std::to_array<Rhi::SampledTexture>"))
        self.assertEqual(re.findall(r'\{"(\w+)"', bindings),
                         ["u_current", "u_history", "u_motion", "u_sceneDepth",
                          "u_historyDepth", "u_reactive", "u_composition", "u_disocclusion"])
        self.assertIn('{"u_sceneDepth", depth}', bindings)
        self.assertIn('{"u_history", plan.history_valid ? m_images[read] : scene.color}', bindings)
        self.assertIn('{"u_historyDepth", plan.history_valid ? m_depths[read] : depth}', bindings)
        self.assertIn('{"u_previousClip", previous_clip}', execute)
        self.assertIn("frozen ? Rhi::TextureHandle{} : m_depths[write]", execute)
        self.assertIn(".textures = textures", execute)

    def test_taau_only_interior_sky_bypasses_accumulation(self):
        main = block(read(ROOT / "res/shaders/taau_resolve.frag"), "void main()")
        self.assertIn("if (skyDepth <= 0.0)", main)
        scan = block(main, "if (skyDepth <= 0.0)")
        self.assertIn("float skyDepth = HistoryDepth;", main)
        rows = block(scan, "for (int dy = -1; dy <= 1; ++dy)")
        samples = compact(block(rows, "for (int dx = -1; dx <= 1; ++dx)"))
        self.assertEqual(samples,
                         "vec2 depthUV = clamp(TexCoords + vec2(float(dx), float(dy)) * u_texel, "
                         "vec2(0.0), vec2(1.0)); "
                         "skyDepth = max(skyDepth, texture(u_sceneDepth, depthUV).r);")
        bypass = re.search(r"if \((u_history_valid == 0 \|\| [^\n]+)\)", main).group(1)
        early = block(main, "if (" + bypass + ")")
        self.assertEqual(compact(early), "FragColor = vec4(curr, domeMask); return;")
        self.assertLess(main.index(scan), main.index(early))
        # Evaluate the production bypass after the pinned max-depth reduction.
        # Cover every neighbour (including diagonals), tiny positive depths, and
        # border replication for a one-texel image and all four image corners.
        grids = [("interior", [[0.0] * 3 for _ in range(3)], 1, 1, True),
                 ("one sky texel", [[0.0]], 0, 0, True),
                 ("one geometry texel", [[1.0]], 0, 0, False)]
        for y in range(3):
            for x in range(3):
                for depth in (1e-7, 1.0):
                    grid = [[0.0] * 3 for _ in range(3)]
                    grid[y][x] = depth
                    grids.append((f"geometry {x},{y} depth {depth}", grid, 1, 1, False))
        for x, y in ((0, 0), (2, 0), (0, 2), (2, 2)):
            clear = [[0.0] * 3 for _ in range(3)]
            edge = [[0.0] * 3 for _ in range(3)]
            edge[1][1] = 0.5
            grids.extend((("clear corner", clear, x, y, True),
                          ("edge corner", edge, x, y, False)))
        for name, grid, x, y, interior in grids:
            for valid in (0, 1):
                with self.subTest(case=name, history_valid=valid):
                    depths = [grid[max(0, min(len(grid) - 1, y + dy))]
                                  [max(0, min(len(grid[0]) - 1, x + dx))]
                              for dy in range(-1, 2) for dx in range(-1, 2)]
                    skipped = cpp_expression(bypass, u_history_valid=valid, skyDepth=max(depths))
                    self.assertEqual(skipped, not valid or interior)
        # Once the bypass falls through, in-bounds edge history must reach both
        # the existing clamp and blend without another unconditional early exit.
        accumulation = main[main.index(early) + len(early) + 1:]
        offscreen = re.search(r"if \((!\(histUV\.x >= .*?)\)\s*\{", accumulation).group(1)
        self.assertFalse(cpp_expression(offscreen, **{"histUV.x": 0.5, "histUV.y": 0.5}))
        self.assertFalse(cpp_expression(offscreen, **{"histUV.x": 0.0, "histUV.y": 1.0}))
        for x, y in ((-0.01, 0.5), (1.0, 0.5), (1.01, 0.5), (0.5, -0.01),
                     (0.5, 0.0), (0.5, 1.01), (math.nan, 0.5), (0.5, math.nan)):
            self.assertTrue(cpp_expression(offscreen, **{"histUV.x": x, "histUV.y": y}))
        offscreen_body = block(accumulation, "if (" + offscreen + ")")
        depth_fetch = accumulation.index("texelFetch(u_historyDepth, previous, 0)")
        self.assertLess(accumulation.index(offscreen_body), depth_fetch)
        self.assertIn("u_previousClip * vec4(ndc, HistoryDepth, 1.0)", accumulation)
        mismatch = block(accumulation, "if ((HistoryDepth > 0.0 && expected <= 0.0)")
        self.assertIn("abs(stored - expected) <= tolerance", accumulation)
        self.assertEqual(compact(mismatch), "FragColor = vec4(curr, domeMask); return;")
        self.assertLess(accumulation.index("abs(stored - expected)"), accumulation.index("texture(u_history,"))
        self.assertEqual(accumulation.count("return;"),
                         offscreen_body.count("return;") + mismatch.count("return;"))
        self.assertLess(accumulation.index("hist = clamp(hist, nmin, nmax);"),
                        accumulation.index("vec3 resolved = mix(curr, hist, blend);"))

    def test_taau_copy_uses_screen_source_and_internal_destination(self):
        execute = block(read(CLIENT / "rendering/passes/TaauPass.cpp"), "void TaauPass::execute(")
        self.assertIn(".width = ctx.screen_width", execute)
        self.assertIn(".height = ctx.screen_height", execute)
        self.assertIn("scene.target, {ctx.internal_w(), ctx.internal_h()}", compact(execute))
        self.assertIn(".state = resolve", execute)
        encoder = read(CLIENT / "rendering/rhi/gl/GraphicsDevice.cpp")
        copy = block(encoder, "void encode(const Draw& draw, const ResolvedDraw& r, Resolve state)")
        copies = re.findall(r"glBlitFramebuffer\((.*?)\);", copy, re.S)
        self.assertEqual(len(copies), 1)
        arguments = [compact(arg) for arg in copies[0].split(",")]
        self.assertEqual(arguments[8:], ["GL_COLOR_BUFFER_BIT", "GL_NEAREST"])
        self.assertIn("viewport({draw.width, draw.height});", copy)
        self.assertIn("glBindFramebuffer(GL_READ_FRAMEBUFFER, r.target);", copy)
        self.assertIn("glBindFramebuffer(GL_DRAW_FRAMEBUFFER, r.copy_to);", copy)
        for width, height, internal_w, internal_h in (
                (1920, 1080, 960, 540), (1919, 1079, 960, 540),
                (1920, 1080, 1920, 1080), (1, 1, 1, 1), (1920, 1080, 0, 0)):
            with self.subTest(screen=(width, height), internal=(internal_w, internal_h)):
                dest_w, dest_h = internal_w or width, internal_h or height
                values = {"size(draw.width)": width, "size(draw.height)": height,
                          "size(state.copy_extent.width)": dest_w, "size(state.copy_extent.height)": dest_h}
                rectangle = [cpp_expression(arg, **values) for arg in arguments[:8]]
                self.assertEqual(rectangle, [0, 0, width, height, 0, 0, dest_w, dest_h])


class TaauReplayLifetimeWiring(unittest.TestCase):
    def test_replay_storage_is_released_outside_the_gl_guard_on_every_exit(self):
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        pair = block(pipeline, "bool RenderPipeline::render_far_world_off_pair(")
        release = block(pair, "const ReplayRollback release_replay(")
        self.assertIn("[this]() noexcept", pair)
        self.assertIn("m_taau_pass->release_replay(m_render_registry);", release)
        self.assertLess(pair.index("const ReplayRollback release_replay("),
                        pair.index("RunFarWorldReplay("))
        self.assertLess(pair.index("RunFarWorldReplay("),
                        pair.index("m_taau_pass->prepare_replay(m_render_registry)"))
        taau = read(CLIENT / "rendering/passes/TaauPass.cpp")
        release = block(taau, "void TaauPass::release_replay(")
        self.assertIn("if (!m_replay_output)", release)
        backend = block(read(CLIENT / "rendering/rhi/gl/DrawResources.cpp"), "void detach_color(")
        self.assertIn("glIsFramebuffer(target)", backend)
        self.assertIn("glNamedFramebufferTexture(target, GL_COLOR_ATTACHMENT0, 0, 0)", backend)
        detach = "Rhi::detach_color(registry, m_replay_fbo)"
        destroy = 'registry.destroy_owned("taau_replay_output")'
        self.assertLess(release.index(detach), release.index(destroy))
        self.assertLess(release.index(destroy), release.index("m_replay_output = 0"))
        self.assertNotIn("create_texture", block(taau, "void TaauPass::execute("))
        self.assertNotIn("taau_replay_output", block(taau, "void TaauPass::init("))


def flash_upload_pairs(lighting):
    """Return (generated uniform, setter, value) for each flash slot in LightingPass."""
    loop = compact(block(lighting, "for (std::size_t i = 0; i < flash_count; ++i)"))
    generated = re.search(r"::Names\{(.*?)\};", loop)
    assert generated, "flash names are no longer generated as one Names initializer"
    names = []
    for element in generated[1].split(","):
        parsed = re.fullmatch(r'\s*"(\w+)" \+ suffix\s*', element)
        assert parsed, f"unexpected generated flash name: {element!r}"
        names.append(parsed[1])
    uploads = re.findall(r"->set(Vec2|Float|Int)\(names\[(\d+)\], ([^;]+)\);", loop)
    assert sorted(int(slot) for _setter, slot, _value in uploads) == list(range(len(names))), \
        "every generated flash name needs exactly one upload"
    by_slot = {int(slot): (setter, value) for setter, slot, value in uploads}
    return [(name, *by_slot[slot]) for slot, name in enumerate(names)]


class StormLightningWiring(unittest.TestCase):
    def test_every_scenario_projects_world_geometry_without_screen_remapping(self):
        sweep = read(CLIENT / "core/scenarios/WorldVisualSweep.cpp")
        drive = read(CLIENT / "core/ScenarioRunnerDrive.cpp")
        callers = (sweep, block(drive, "bool ScenarioRunnerImpl::driveWeatherVisual()"),
                   block(drive, "bool ScenarioRunnerImpl::drivePrecipitation()"))
        for caller in callers:
            with self.subTest(caller=caller[:80]):
                self.assertIn("ProjectLightningBolt(", caller)
                self.assertIn("ComposeLiveStrikes(", caller)
                self.assertIn("kMaxBoltSegmentPoints", caller)
                self.assertIn("LiveBoltViewMargin(", caller)
                self.assertNotIn("map_point", caller)
                self.assertNotIn("cloud_darkness", caller)
                self.assertNotIn("cloud_anchor_ndc", caller)
        weather = block(sweep, "const auto apply_weather")
        self.assertIn("glm::vec3(anchor) + glm::vec3(150.0f, 0.0f, 0.0f)", weather)
        self.assertNotIn("camera->Front", weather)
        self.assertNotIn("camera->Position) +", weather)
        self.assertIn("cstate.coverage_amount = 0.85f", weather)
        for caller in callers[1:]:
            self.assertIn("gameSession->GetMetadata().spawnPoint", caller)
            self.assertIn("TowardSunDirection(0.04f)", caller)
            self.assertIn("GetProjectionMatrix(std::max(1, width), std::max(1, height))", caller)
        self.assertIn("world ? world->GetTerrainHeightAt(strike_xz.x, strike_xz.z) : spawn.y",
                      compact(callers[1]))
        for caller in (weather, callers[2]):
            self.assertIn("std::abs(projected.strike_ndc.x) <= 1.0f", caller)
            self.assertIn("std::abs(projected.strike_ndc.y) <= 1.0f", caller)
            self.assertIn("ground_on_screen ?", caller)
            guard = re.search(r"const bool ground_on_screen =\s*(.*?);", caller, re.S)[1]
            guard = guard.replace("Luminumbra::Rendering::", "").replace("1.0f", "1.0")
            for x in (-1.1, -1.0, 0.0, 1.0, 1.1):
                for y in (-1.1, -1.0, 0.0, 1.0, 1.1):
                    with self.subTest(x=x, y=y):
                        visible = cpp_expression(guard, **{
                            "IsLiveBoltPenUp(projected.strike_ndc)": False,
                            "std::abs(projected.strike_ndc.x)": abs(x),
                            "std::abs(projected.strike_ndc.y)": abs(y)})
                        self.assertEqual(visible, abs(x) <= 1.0 and abs(y) <= 1.0)
            self.assertFalse(cpp_expression(guard, **{
                "IsLiveBoltPenUp(projected.strike_ndc)": True,
                "std::abs(projected.strike_ndc.x)": 3.0,
                "std::abs(projected.strike_ndc.y)": 3.0}))

    def test_projection_preserves_offscreen_coordinates_and_breaks_invalid_strokes(self):
        source = read(CLIENT / "rendering/LightningBolt.h")
        self.assertIn("inline ProjectedLiveStrike ProjectLightningBolt(", source)
        project = block(source, "inline ProjectedLiveStrike ProjectLightningBolt(")
        self.assertIn("view_projection * glm::vec4(point, 1.0f)", project)
        self.assertIn("const glm::vec2 ndc(clip.x / clip.w, clip.y / clip.w);", project)
        self.assertNotIn("clamp", project)
        live = block(read(CLIENT / "main_client.cpp"), "const auto project =")
        for projection, sentinel_return in (
                (project, "return kLiveBoltPenUp;"),
                (live, "return Luminumbra::Rendering::kLiveBoltPenUp;")):
            predicate = re.search(r"if \(([^\n]+)\) \{", projection)
            self.assertIsNotNone(predicate)
            self.assertIn("!std::isfinite(clip.w)", predicate[1])
            for w, accepted in ((-1, False), (0, False), (float("nan"), False),
                                (float("inf"), False), (-float("inf"), False),
                                (0.001, True), (10, True)):
                with self.subTest(w=w):
                    expression = predicate[1].replace("0.0f", "0.0").replace(
                        "std::isfinite(clip.w)", "true" if math.isfinite(w) else "false")
                    self.assertEqual(not cpp_expression(expression, true=True, false=False,
                                                        **{"clip.w": w}), accepted)
            invalid = block(projection, "if (!std::isfinite(ndc.x)")
            self.assertIn(sentinel_return, invalid)
            predicate = re.search(r"if \((!std::isfinite\(ndc.x\)[^\n]+)\) \{", projection)[1]
            for x in (0.0, 2.0, float("nan"), float("inf")):
                for y in (0.0, -2.0, float("nan"), -float("inf")):
                    with self.subTest(x=x, y=y):
                        expression = predicate.replace(
                            "std::isfinite(ndc.x)", "true" if math.isfinite(x) else "false").replace(
                            "std::isfinite(ndc.y)", "true" if math.isfinite(y) else "false")
                        self.assertEqual(cpp_expression(expression, true=True, false=False),
                                         not (math.isfinite(x) and math.isfinite(y)))
        self.assertIn("project_stroke(bolt.main_channel)", project)
        self.assertIn("project_stroke(branch)", project)
        self.assertIn("project(bolt.ground_point)", project)

    def test_flash_has_finite_support_and_scales_with_scene_luminance(self):
        shader = read(ROOT / "res/shaders/lightning_overlay.frag")
        self.assertIn("float flashResponse(", shader)
        response = block(shader, "float flashResponse(")
        expression = re.search(r"return\s+([^;]+);", response)[1]

        def clamp(value, low, high):
            return max(low, min(high, value))

        def smoothstep(low, high, value):
            fraction = clamp((value - low) / (high - low), 0.0, 1.0)
            return fraction * fraction * (3.0 - 2.0 * fraction)

        tree = ast.parse(expression, mode="eval")
        allowed = (ast.Expression, ast.BinOp, ast.Add, ast.Sub, ast.Mult, ast.Call,
                   ast.Name, ast.Load, ast.Constant)
        self.assertTrue(all(isinstance(node, allowed) for node in ast.walk(tree)))
        self.assertTrue(all(node.func.id in ("smoothstep", "clamp")
                            for node in ast.walk(tree) if isinstance(node, ast.Call)))
        code = compile(tree, "<shader flash response>", "eval")

        def evaluate(distance, luma):
            return eval(code, {"__builtins__": {}}, dict(
                smoothstep=smoothstep, clamp=clamp,
                distanceToStrike=distance, sceneLuma=luma))

        for distance in (0.0, 0.8, 1.6, 4.0):
            for luma in (0.0, 0.001, 0.01, 0.1, 1.0):
                with self.subTest(distance=distance, luma=luma):
                    value = evaluate(distance, luma)
                    self.assertTrue(math.isfinite(value))
                    self.assertGreaterEqual(value, 0.0)
                    self.assertLessEqual(value, 1.0)
                    if distance >= 1.6 or luma == 0.0:
                        self.assertEqual(value, 0.0)
        self.assertAlmostEqual(evaluate(0.8, 0.01), 10 * evaluate(0.8, 0.001))
        self.assertGreater(evaluate(0.0, 0.1), evaluate(0.8, 0.1))
        main = block(shader, "void main()")
        self.assertIn("length((ndc - centre) * vec2(u_aspect, 1.0))", main)
        self.assertIn("dot(color, vec3(0.2126, 0.7152, 0.0722))", main)
        self.assertIn("flashResponse(distanceToStrike, sceneLuma)", main)
        self.assertIn("flash = max(flash, u_flashPulse[i] * response);", main)
        self.assertIn("color += u_color * flash;", main)
        self.assertIn("if (u_active == 1 && u_pulse > 0.0)", main)
        self.assertNotIn("u_cloud", shader)
        self.assertNotIn("fbm(", shader)
        lighting = read(CLIENT / "rendering/passes/LightingPass.cpp")
        self.assertNotIn('setVec2("u_cloudNdc"', lighting)
        self.assertNotIn('setFloat("u_cloudDark"', lighting)

    def test_offscreen_strongest_strike_keeps_a_bounded_scene_flash(self):
        shader = read(ROOT / "res/shaders/lightning_overlay.frag")
        self.assertIn("float offscreenFlashFloor(", shader)

        def clamp(value, low, high):
            return max(low, min(high, value))

        def smoothstep(low, high, value):
            fraction = clamp((value - low) / (high - low), 0.0, 1.0)
            return fraction * fraction * (3.0 - 2.0 * fraction)

        def compiled(signature):
            expression = re.search(r"return\s+([^;]+);", block(shader, signature))[1]
            tree = ast.parse(expression, mode="eval")
            allowed = (ast.Expression, ast.BinOp, ast.Add, ast.Sub, ast.Mult, ast.Call,
                       ast.Name, ast.Load, ast.Constant)
            self.assertTrue(all(isinstance(node, allowed) for node in ast.walk(tree)))
            return compile(tree, "<shader " + signature + ">", "eval")

        response = compiled("float flashResponse(")
        floor = compiled("float offscreenFlashFloor(")
        names = dict(smoothstep=smoothstep, clamp=clamp)

        def flash(strike_ndc, pixel_ndc, luma, aspect=1.777):
            distance = math.hypot((pixel_ndc[0] - strike_ndc[0]) * aspect,
                                  pixel_ndc[1] - strike_ndc[1])
            extent = max(abs(strike_ndc[0]), abs(strike_ndc[1]))
            local = eval(response, {"__builtins__": {}},
                         dict(names, distanceToStrike=distance, sceneLuma=luma))
            ambient = eval(floor, {"__builtins__": {}},
                           dict(names, strikeExtent=extent, sceneLuma=luma))
            if strike_ndc == (-3.0, -3.0):
                local = 0.0
            if extent <= 1.0:
                ambient = 0.0
            return max(local, ambient)

        pen_up = (-3.0, -3.0)
        visible_bolt = (0.6, 0.2)
        for luma in (0.001, 0.05, 0.5):
            with self.subTest(luma=luma):
                self.assertGreater(flash(pen_up, visible_bolt, luma), 0.0)
                self.assertGreater(flash(pen_up, (-0.9, 0.9), luma), 0.0)
                self.assertLessEqual(flash(pen_up, visible_bolt, luma), 0.35)
                self.assertGreater(flash((5.0, 0.0), (-1.0, 0.0), luma), 0.0)
        for extent in (0.0, 0.5, 1.0):
            with self.subTest(extent=extent):
                self.assertEqual(eval(floor, {"__builtins__": {}},
                                      dict(names, strikeExtent=extent, sceneLuma=1.0)), 0.0)
        self.assertEqual(flash(pen_up, visible_bolt, 0.0), 0.0)
        previous = 0.0
        for step in range(0, 41):
            extent = 0.9 + step * 0.01
            value = eval(floor, {"__builtins__": {}},
                         dict(names, strikeExtent=extent, sceneLuma=1.0))
            self.assertGreaterEqual(value, previous)
            self.assertLessEqual(value - previous, 0.05)
            previous = value
        main = block(shader, "void main()")
        self.assertIn("max(abs(centre.x), abs(centre.y))", main)
        offscreen = block(main, "if (u_flashOnscreen[i] == 0)")
        self.assertIn("offscreenFlashFloor(strikeExtent, sceneLuma)", offscreen)
        local = block(main, "if (!all(equal(centre, kLiveBoltPenUp)))")
        self.assertIn("response = flashResponse(distanceToStrike, sceneLuma);", local)
        self.assertNotIn("flashResponse(", offscreen)
        self.assertNotIn("offscreenFlashFloor(", local)
        self.assertEqual(main.count("offscreenFlashFloor("), 1)
        self.assertIn("if (i >= u_flashCount) break;", main)
        self.assertIn("for (int i = 0; i < MAX_STRIKE_FLASHES; ++i)", main)
        update = re.search(r"flash = (max\(flash, u_flashPulse\[i\] \* response\));", main)[1]
        update = update.replace("u_flashPulse[i]", "pulse")
        code = compile(ast.parse(update, mode="eval"), "<shader flash max>", "eval")

        def combined(strikes, pixel, luma, aspect=1.777):
            value = 0.0
            for centre, pulse in strikes:
                value = eval(code, {"__builtins__": {}}, dict(
                    max=max, flash=value, pulse=pulse,
                    response=flash(centre, pixel, luma, aspect)))
            return value

        # A visible weaker strike retains its full localized response, even when
        # a stronger behind-camera strike contributes the offscreen floor.
        strikes = ((pen_up, 0.9), (visible_bolt, 0.4))
        self.assertEqual(combined(strikes, visible_bolt, 0.5), 0.4)
        self.assertEqual(combined(tuple(reversed(strikes)), visible_bolt, 0.5), 0.4)
        self.assertAlmostEqual(combined(strikes, (-0.9, 0.9), 0.5), 0.9 * 0.35)
        # A behind-camera sentinel receives only the bounded floor.
        self.assertEqual(flash(pen_up, (-1.0, -1.0), 1.0, 0.01), 0.35)
        # Two onscreen centres each win at their own pixel; overlapping flashes use
        # a max rather than a sum. The old strongest-only result is zero on the left.
        pair = (((-0.8, 0.0), 0.2), ((0.8, 0.0), 0.4))
        self.assertEqual(combined(pair, (-0.8, 0.0), 0.5), 0.2)
        self.assertEqual(combined(pair, (0.8, 0.0), 0.5), 0.4)
        self.assertEqual(combined(((visible_bolt, 0.4),) * 2, visible_bolt, 0.5), 0.4)
        self.assertEqual(combined((), visible_bolt, 0.5), 0.0)
        self.assertEqual(combined(strikes, visible_bolt, 0.0), 0.0)
        for centre in ((0.0, 0.0), (-1.0, 1.0), (1.0, -1.0)):
            for pixel in ((0.0, 0.0), (-0.9, 0.9), (0.7, -0.4)):
                for luma in (0.0, 0.001, 0.1, 1.0):
                    for pulse in (0.0, 0.42, 3.0):
                        with self.subTest(centre=centre, pixel=pixel, luma=luma, pulse=pulse):
                            distance = math.hypot((pixel[0] - centre[0]) * 1.777,
                                                  pixel[1] - centre[1])
                            previous = pulse * eval(response, {"__builtins__": {}},
                                                    dict(names, distanceToStrike=distance,
                                                         sceneLuma=luma))
                            self.assertEqual(combined(((centre, pulse),), pixel, luma), previous)

    def test_flash_list_is_carried_by_every_producer_and_uniform_upload(self):
        header = read(CLIENT / "rendering/LiveStrikeFlash.h")
        cap = re.search(r"kMaxLiveStrikeFlashes = (\d+);", header)[1]
        shader = read(ROOT / "res/shaders/lightning_overlay.frag")
        self.assertIn("#define MAX_STRIKE_FLASHES " + cap, shader)
        for uniform in ("u_flashNdc", "u_flashPulse", "u_flashOnscreen"):
            self.assertIn(uniform + "[MAX_STRIKE_FLASHES]", shader)
        frame = read(CLIENT / "rendering/RenderFrameTypes.h")
        self.assertIn("LiveStrikeFlashList flashes;", frame)
        lighting = read(CLIENT / "rendering/passes/LightingPass.cpp")
        self.assertIn("std::min(lit.flashes.count, kMaxLiveStrikeFlashes)", lighting)
        self.assertIn('setInt("u_flashCount", static_cast<int>(flash_count))', lighting)
        self.assertIn("for (std::size_t i = 0; i < flash_count; ++i)", lighting)
        self.assertIn("const auto& flash = lit.flashes.entries[i];", lighting)
        # Indexed names are built once per shader generation, then uploaded by slot.
        # Pair each generated name with the setter and value that uploads it, so a
        # swapped name order cannot pass while every separate fragment still matches.
        self.assertEqual(
            flash_upload_pairs(lighting),
            [("u_flashNdc", "Vec2", "flash.strike_ndc"),
             ("u_flashPulse", "Float", "flash.pulse"),
             ("u_flashOnscreen", "Int", "flash.onscreen ? 1 : 0")])
        for uniform, setter, _value in flash_upload_pairs(lighting):
            declared = re.search(r"uniform (\w+)\s+" + uniform + r"\[MAX_STRIKE_FLASHES\];", shader)
            self.assertIsNotNone(declared, uniform)
            self.assertEqual({"vec2": "Vec2", "float": "Float", "int": "Int"}[declared[1]],
                             setter, uniform)

    def test_flash_upload_pairing_rejects_swapped_generated_names(self):
        lighting = read(CLIENT / "rendering/passes/LightingPass.cpp")
        expected = flash_upload_pairs(lighting)
        swapped = ('"u_flashNdc" + suffix, "u_flashPulse" + suffix, "u_flashOnscreen" + suffix')
        self.assertIn(swapped, lighting)
        mutated = lighting.replace(
            swapped,
            '"u_flashPulse" + suffix, "u_flashNdc" + suffix, "u_flashOnscreen" + suffix')
        self.assertNotEqual(flash_upload_pairs(mutated), expected)
        # A fourth uploaded slot without a generated name is refused outright.
        extra = lighting.replace(
            "m_lightning_overlay_shader->setInt(names[2], flash.onscreen ? 1 : 0);",
            "m_lightning_overlay_shader->setInt(names[2], flash.onscreen ? 1 : 0);\n"
            "        m_lightning_overlay_shader->setFloat(names[3], flash.pulse);")
        with self.assertRaises(AssertionError):
            flash_upload_pairs(extra)
        for path in ("core/ScenarioRunnerDrive.cpp", "core/scenarios/WorldVisualSweep.cpp"):
            source = read(CLIENT / path)
            self.assertEqual(source.count("lstate.flashes = composed.flashes;"),
                             source.count("ComposeLiveStrikes("))
        live = read(CLIENT / "main_client.cpp")
        self.assertIn("g_app.weather.liveBolt.flashes = composed.flashes;", live)
        self.assertIn("Luminumbra::Rendering::SelectLiveStrikeFlashCandidates( pulses)", compact(live))
        self.assertIn("for (const std::size_t index : flash_selected)", live)
        self.assertIn("std::sort(frame_indices.begin(), frame_indices.end());", live)
        self.assertIn("for (const std::size_t index : frame_indices)", live)
        self.assertNotIn("pulses[strongest]", live)

    def test_live_strike_visibility_gates_thunder_and_sets_ground_flash(self):
        live = read(CLIENT / "main_client.cpp")
        bridge = read(CLIENT / "app/StrikePresentation.h")
        self.assertIn("ConsumeStrikeSchedule( live_weather->StrikeSchedule(),", compact(live))
        self.assertIn("g_app.audio.pendingThunder);", live)
        self.assertIn("g_app.weather.liveBolt.ground_flash = ground_flash;", live)
        self.assertIn("g_app.weather.liveBolt.ground_ndc = ground_ndc;", live)
        self.assertIn("continue;", block(bridge, "if (!view.visible)"))
        gate = bridge.index("if (!view.visible)")
        self.assertLess(bridge.index("Rendering::EvaluateLiveStrike("), gate)
        self.assertLess(gate, bridge.index(
            "thunder.push_back({strike, now_seconds, distance, ground_y, listener})"))
        self.assertLess(live.index("g_app.audio.pendingThunder);"),
                        live.index("g_app.audio.DispatchThunder(*audioManager, glfwGetTime());"))
        self.assertLess(gate, bridge.index("frame.strikes.push_back({strike, ground_y})"))
        self.assertIn("flash_only.source = consumed[index];", live)
        self.assertIn("BuildLightningBolt( consumed[index])", compact(live))

    def test_live_ground_bloom_carries_touchdown_depth(self):
        live = read(CLIENT / "main_client.cpp")
        self.assertIn("g_app.weather.liveBolt.ground_inverse_depth = ground_inverse_depth;",
                      compact(live))
        ground = block(live, "// Only the at most 56 frame candidates can light the ground.")
        self.assertIn("const auto ndc = project(clip);", ground)
        self.assertIn("const float inverse_depth = 1.0f / clip.w;", ground)
        self.assertIn("continue;", block(ground, "if (!std::isfinite(inverse_depth)"))
        self.assertIn("!(inverse_depth > 0.0f)", ground)
        self.assertIn("ground_inverse_depth = inverse_depth;", ground)
        frame = read(CLIENT / "rendering/RenderFrameTypes.h")
        self.assertIn("float ground_inverse_depth = 0.0f;", frame)
        lighting = read(CLIENT / "rendering/passes/LightingPass.cpp")
        self.assertIn('setFloat("u_groundInverseDepth", lit.ground_inverse_depth)', lighting)

    def test_live_weather_samples_camera_once_for_bridge_and_strikes(self):
        live = read(CLIENT / "main_client.cpp")
        guard = "if (g_systemConfig.enabled(luminumbra::core::SysKey::RenderLiveWeather))"
        weather = block(live, guard)
        self.assertEqual(live.count(guard), 1)
        self.assertEqual(live.count("SampleAt(cam_pos)"), 1)
        self.assertNotIn("lweather->SampleAt", live)
        self.assertEqual(weather.count("GetWeatherSystem()"), 1)
        self.assertEqual(weather.count("const Luminumbra::Vec3 cam_pos("), 1)
        self.assertIn("const auto wsample = Luminumbra::Rendering::WeatherBridge::LocalSample("
                      " live_weather->SampleAt(cam_pos), biome);", compact(weather))
        self.assertIn(".category = wsample.category", weather)
        self.assertIn(".precip_intensity = wsample.precip_intensity", weather)
        self.assertIn(".storm_intensity = wsample.storm_intensity", weather)
        self.assertLess(weather.index("BuildWeatherRenderState("),
                        weather.index("consumedStrikes.AdvanceTo(sim_tick)"))
        self.assertLess(weather.index("BuildCloudRenderState("),
                        weather.index("consumedStrikes.AdvanceTo(sim_tick)"))
        self.assertNotIn("authoringPreview.Restore", weather)

    def test_storm_does_not_add_a_night_visibility_floor(self):
        weather = read(ROOT / "res/shaders/weather_system.frag")
        sky = read(ROOT / "res/shaders/skybox.frag")
        self.assertNotIn("floorLift", weather)
        self.assertNotIn("stormMurk", sky)
        self.assertNotIn("nightStormFloor", sky)
        self.assertIn("finalColor *= dim;", weather)
        self.assertIn("u_stormSkyFloor", sky)  # still gates stars under overcast

class TerrainMaterialWiring(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.shaders = ROOT / "res/shaders"
        cls.fragment = read(cls.shaders / "g_buffer.frag")
        cls.terrain = read(cls.shaders / "g_buffer.vert")

    def test_material_interface_matches_all_shipping_vertex_paths(self):
        fragment_interface = compact(block(self.fragment, "in VS_OUT"))
        for name in ("g_buffer.vert", "instanced_mesh.vert", "skinned_mesh.vert"):
            source = read(self.shaders / name)
            with self.subTest(vertex=name):
                # Ignore comments when comparing the complete linked interface.
                interface = lambda value: compact(re.sub(r"//[^\n]*", "", value))
                self.assertEqual(interface(block(source, "out VS_OUT")),
                                 interface(block(self.fragment, "in VS_OUT")))
                self.assertIn("flat vec3 PropVariation;", fragment_interface)
                variation = "aPropVariation" if name == "instanced_mesh.vert" else "vec3(0.0)"
                self.assertIn(f"vs_out.PropVariation = {variation};", source)
                self.assertIn("flat vec3 PropStory;", fragment_interface)
                self.assertIn("flat vec4 PropMarks;", fragment_interface)
                self.assertIn("flat vec2 PropFire;", fragment_interface)
                instanced = name == "instanced_mesh.vert"
                story = "aPropStory.xyz" if instanced else "vec3(0.0)"
                marks = "vec4(aPropStory.w, aPropMarks.xy, aInstanceMatrix[3].y)" if instanced else "vec4(0.0)"
                fire = "aPropMarks.zw" if instanced else "vec2(0.0)"
                self.assertIn(f"vs_out.PropStory = {story};", source)
                self.assertIn(f"vs_out.PropMarks = {marks};", source)
                self.assertIn(f"vs_out.PropFire = {fire};", source)
                self.assertIn("vec4 GroundWeights;", fragment_interface)
                self.assertIn("float DeepslateWeight;", fragment_interface)
                if name != "g_buffer.vert":
                    self.assertIn("vs_out.GroundWeights = vec4(0.0);", source)
                    self.assertIn("vs_out.DeepslateWeight = 0.0;", source)
        self.assertIn("vec4(equal(uvec4(aMaterialID), uvec4(1u, 2u, 3u, 4u)))",
                      self.terrain)
        self.assertIn("vs_out.DeepslateWeight = aMaterialID == 5u ? 1.0 : 0.0;",
                      self.terrain)
        self.assertNotIn("flat vec4 GroundWeights", self.fragment)
        self.assertNotIn("flat float DeepslateWeight", self.fragment)

    def test_natural_materials_blend_all_surface_channels_before_lighting(self):
        main = block(self.fragment, "void main()")
        blend = block(main, "if (naturalCoverage)")
        self.assertIn("fs_in.MaterialID >= 1u && fs_in.MaterialID <= 5u", main)
        self.assertIn("dot(fs_in.GroundWeights, vec4(1.0)) + fs_in.DeepslateWeight", main)
        self.assertIn("for (int lane = 0; lane < 5; ++lane)", blend)
        lane = block(blend, "if (weight > 0.0)")
        self.assertIn("float w = weight / coverage;", lane)
        self.assertIn("w = max(w + min(w, 0.35 * nearFade * relief), 0.0);", lane)
        self.assertIn("total += w;", lane)
        self.assertIn("float inverseTotal = 1.0 / max(total, 1e-5);", blend)
        self.assertIn("terrainSurface(uint(lane + 1)", lane)
        self.assertIn("vec3 laneN = geomN;", lane)
        for output, sampled in (("albedo", "laneAlbedo"), ("worldN", "laneN"),
                                ("roughness", "laneRoughness"),
                                ("metallic", "laneMetallic"), ("ao", "laneAO")):
            with self.subTest(channel=output):
                self.assertRegex(blend, rf"{output} = (vec3\()?0\.0")
                self.assertIn(f"{output} += {sampled} * w;", lane)
                if output != "worldN":
                    self.assertIn(f"{output} *= inverseTotal;", blend)
        self.assertIn("groundMix[lane % 4] += w;", lane)
        self.assertIn("groundMix *= inverseTotal;", blend)
        self.assertIn("u_surfaceGround * groundMix", main)
        self.assertIn("worldN = normalize(worldN);", blend)
        surface = block(self.fragment, "void terrainSurface(")
        self.assertIn("float matIndex = float(materialId) / 255.0;", surface)
        self.assertIn("baseAlbedo *= albedoScale * albedoTint;", surface)
        self.assertLess(surface.index("baseAlbedo *= albedoScale * albedoTint;"),
                        surface.index("baseAlbedo = mix(baseAlbedo, rockAlbedo, rockW);"))
        self.assertIn("albedo = baseAlbedo;", surface)
        # No new coverage path can change the material-ID attachment or water ownership.
        self.assertIn("float material_id_normalized = float(fs_in.MaterialID) / 255.0;", main)
        self.assertIn("farLiveOwns(local, fs_in.MaterialID)", main)
        self.assertIn("discard;", block(main, "if (fs_in.MaterialID == 7u)"))
        fallback = compact(block(main, "} else if ((texInfo.a > 0.5"))
        self.assertIn("terrainSurface(fs_in.MaterialID, fs_in.WorldPos, worldDx, worldDy,", fallback)
        self.assertIn("(texInfo.a > 0.5 || naturalCoverage) && u_forceFlat == 0", main)
        self.assertLess(main.index("if (proceduralLeaf)"), main.index("if (naturalCoverage)"))
        self.assertLess(main.index("u_skinnedAlbedoLayer >= 0"), main.index("if (naturalCoverage)"))
        self.assertIn("albedo = materialAlbedo(materialId);", surface)
        self.assertLess(surface.index("albedo = materialAlbedo(materialId);"),
                        surface.index("if (texInfo.a <= 0.5) return;"))
        self.assertIn("if (texInfo.a <= 0.5) return;", surface)
        self.assertIn("(u_terrainRoughnessValid == 1)", surface)

    def test_coverage_guard_keeps_partial_and_non_ground_surfaces_on_fallback(self):
        main = block(self.fragment, "void main()")
        match = re.search(r"bool naturalCoverage = ([^;]+);", main)
        self.assertIsNotNone(match)
        predicate = re.sub(r"(\d+)u\b", r"\1", match.group(1))
        for material_id in (0, 1, 2, 3, 4, 5, 6, 7, 200, 255, 2**32 - 1):
            for coverage in (0.0, 0.25, 0.5, 0.998, 1.0, 1.0000001):
                with self.subTest(material=material_id, coverage=coverage):
                    accepts = cpp_expression(predicate, coverage=coverage,
                                             **{"fs_in.MaterialID": material_id})
                    self.assertEqual(accepts, 1 <= material_id <= 5 and coverage >= 1.0)

    def test_material_blend_gradients_precede_divergence_and_keep_mip_bias(self):
        main = block(self.fragment, "void main()")
        self.assertLess(main.index("dFdx(fs_in.WorldPos)"), main.index("if ("))
        self.assertLess(main.index("dFdy(fs_in.WorldPos)"), main.index("if ("))
        sample = block(self.fragment, "vec4 sampleTerrain(")
        self.assertIn("exp2(u_lodBias)", sample)
        self.assertIn("textureGrad(image, uvw, dx * biasScale, dy * biasScale)", sample)
        for name in ("albedo", "normal", "roughness"):
            surface = block(self.fragment, "triplanar_" + name + "(")
            self.assertNotIn("sampleBias(", surface)
            self.assertNotIn("textureQueryLod(", surface)
            for axis in ("zy", "xz", "xy"):
                self.assertIn(f"dx.{axis} * scale, dy.{axis} * scale", surface)
        self.assertIn("baseLod + kDetailBlurLod + u_lodBias", self.fragment)

    def test_sand_detail_is_world_anchored_and_uses_all_three_arrays(self):
        sand = block(self.fragment, "if (materialId == 4u)")
        self.assertIn("worldPos * 4.17 + vec3(37.0, 17.0, 53.0)", sand)
        self.assertIn("dx * 4.17, detailDy = dy * 4.17", sand)
        self.assertIn("vnoise(worldPos * 0.13)", sand)
        for name in ("albedo", "normal", "roughness"):
            self.assertIn("triplanar_" + name + "(detailPos,", sand)
        self.assertEqual(sand.count("detailDx, detailDy"), 3)
        self.assertIn("if (u_terrainRoughnessValid == 1)", sand)
        self.assertNotIn("gl_FragCoord", sand)
        self.assertNotIn("u_time", sand)

    def test_all_terrain_arrays_enable_bounded_anisotropy_only_when_supported(self):
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        self.assertIn("m_scene_textures.init_terrain_textures(", pipeline)
        textures = read(CLIENT / "rendering/rhi/gl/SceneTextures.cpp")
        terrain = block(textures, "void SceneTextures::init_terrain_textures(")
        self.assertIn("GLAD_GL_VERSION_4_6", terrain)
        self.assertIn('glfwExtensionSupported("GL_ARB_texture_filter_anisotropic")', terrain)
        self.assertIn('glfwExtensionSupported("GL_EXT_texture_filter_anisotropic")', terrain)
        enabled = block(terrain, "if (terrain_anisotropy_supported)")
        self.assertIn("glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY", enabled)
        self.assertIn("std::clamp(maximum_anisotropy, 1.0f, 8.0f)", enabled)
        self.assertEqual(terrain.count("if (terrain_anisotropy_supported)"), 4)
        for binding in ("m_terrainTextureArray", "m_terrainNormalArray", "m_terrainRoughnessArray"):
            # Each setting belongs to its array, before the next array binding.
            after_bind = terrain.split("glBindTexture(GL_TEXTURE_2D_ARRAY, " + binding + ");", 1)[1]
            settings = after_bind.split("glBindTexture(GL_TEXTURE_2D_ARRAY,", 1)[0]
            guarded = block(settings, "if (terrain_anisotropy_supported)")
            self.assertIn("GL_TEXTURE_MAX_ANISOTROPY, terrain_anisotropy", guarded)

class FreeCameraWiring(unittest.TestCase):
    def test_player_view_is_shown_for_the_update_and_detached_again_for_drawing(self):
        loop = block(read(CLIENT / "main_client.cpp"), "while (!glfwWindowShouldClose(window))")
        show = loop.index("g_app.hud.freeCamera.ShowPlayer(*g_camera);")
        apply = loop.index("UpdateFreeCamera(")
        self.assertLess(show, apply)
        self.assertLess(apply, loop.index("UpdateFoliageScatter(", apply))
        self.assertLess(apply, loop.index("renderPipeline.render_frame(", apply))

    def test_free_camera_look_never_reaches_the_player(self):
        callbacks = read(CLIENT / "app/InputCallbacks.cpp")
        mouse = block(callbacks, "void mouse_callback(")
        free = block(mouse, "if (owner == InputOwner::FreeCamera)")
        self.assertIn("app.hud.freeCamera.Look(*camera, xoffset, yoffset);", free)
        self.assertIn("return;", free)
        self.assertLess(mouse.index("if (owner == InputOwner::FreeCamera)"),
                        mouse.index("if (bindings.localBody)"))

    def test_all_capture_modes_pin_the_environment(self):
        main = compact(read(CLIENT / "main_client.cpp"))
        guard = re.search(r"const bool environment_pinned = ([^;]+);", main).group(1)
        flags = ("scenario_config.active()", "g_rb_active", "g_app.capture.timelapse_frames",
                 "g_app.capture.scene_active", "g_app.capture.frame_scan_active",
                 "g_app.capture.render_parity_active", "g_app.capture.survey_active",
                 "g_app.capture.bake_impostor_path.empty()",
                 "g_app.capture.ui_screenshot_screen.empty()", "g_app.capture.ui_thumbs")
        defaults = {flag: flag.endswith(".empty()") for flag in flags}
        self.assertFalse(cpp_expression(guard, **defaults))
        for flag in flags:
            with self.subTest(flag=flag):
                inputs = dict(defaults)
                inputs[flag] = not inputs[flag]
                self.assertTrue(cpp_expression(guard, **inputs))
        self.assertIn("if (!environment_pinned && !g_app.hud.freeCamera.active() && ", main)

    def test_preview_weather_is_restored_before_live_writers_and_menus(self):
        main = read(CLIENT / "main_client.cpp")
        preview = block(main, "struct AuthoringPreview")
        self.assertIn("weather.Restore(", preview)
        loop = block(main, "while (!glfwWindowShouldClose(window))")
        restore = loop.index("authoringPreview.Restore(renderPipeline);")
        for later in ("GameState currentState =", "RenderMenuScreens(",
                      "renderPipeline.set_time_of_day_hold(false);",
                      "renderPipeline.set_world_clock(gameSession->GetWorldClock());",
                      "renderPipeline.set_time_of_day_tick(sim_tick);",
                      "renderPipeline.set_weather_state(weather_state);",
                      "authoringPreview.Apply(renderPipeline, authoring.Preview());"):
            with self.subTest(later=later):
                self.assertLess(restore, loop.index(later))
        apply = loop.index("authoringPreview.Apply(renderPipeline, authoring.Preview());")
        for pin in ("scenario_runner->onPreRenderCapturePins();",
                    "renderPipeline.set_time_of_day(Luminumbra::BenchmarkPose::kTimeOfDay);",
                    "renderPipeline.set_weather(wt, g_app.capture.scene_weather_intensity);"):
            with self.subTest(pin=pin):
                self.assertLess(apply, loop.index(pin))


class TemporalSweepRuntimeWiring(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.main = read(CLIENT / "main_client.cpp")
        cls.config = read(CLIENT / "core/RuntimeScenarioConfig.cpp")
        cls.seam = read(CLIENT / "core/RuntimeScenarioConfig.h")
        cls.capture = read(CLIENT / "core/ScenarioRunnerCapture.cpp")
        cls.backend = block(cls.capture, "struct ScenarioRunnerImpl::RuntimeWorldSweepBackend")

    def test_temporal_startup_and_frame_ownership(self):
        for parser in ("RuntimePathOptions ParseRuntimePathOptions(",
                       "ParseRuntimeScenarioConfig(int argc"):
            body = block(self.config, parser)
            self.assertIn("ParseTemporalAuditRuntimeOptions(argc, argv)", body)
        admission = block(self.config, "ParseTemporalAuditRuntimeOptions(int argc")
        self.assertIn("scenario != ScenarioName::temporal_audit", admission)
        for condition in ("request.start_tick != 0", "request.ticks_per_second != 30",
                          "request.ticks_per_day != 162000", "request.dawn_tick != 27000",
                          "request.dusk_tick != 135000", "!diagnostics.enabled"):
            self.assertIn(condition, admission)
        self.assertNotIn("RefuseUnsupportedTemporalAuditExecution", self.config + self.seam)
        self.assertIn("config.temporal_audit_plan = config.temporal_audit->plan;", self.config)
        for flag in ("--load-world", "--runtime-boot"):
            self.assertIn(f'"{flag}"', admission)
        self.assertIn("presentation_clock().set_capture_tick(0, 60);", self.main)
        self.assertIn("scenario_config.capture_heartbeat = &MainLoopHeartbeat();", self.main)
        self.assertNotIn("if (scenario_config.temporal_audit) { deltaTime = 0.0f; }",
                         compact(self.main))
        self.assertIn("deltaTime = static_cast<float>(scenario_config.temporal_presentation_delta);",
                      self.main)
        # Only the search for a living animal lets the world run before the first picture.
        self.assertIn("const bool timelapse_held = timelapse_waiting && !seeking_wildlife;",
                      self.main)
        self.assertIn("const bool seeking_wildlife = timelapse_waiting && "
                      "currentState == GameState::IN_GAME && "
                      "PhotographsWildlife(g_app, gameSession.get())", compact(self.main))
        simulation = re.search(r"const bool simulate_frame = (.*?);", self.main, re.S).group(1)
        simulation = re.sub(r"Measurement::frame_simulation_enabled\([^;]+\)",
                            "ordinary", simulation)
        advancement = re.search(r"const bool advance_frame_simulation =\s+(.*?);",
                                self.main, re.S).group(1)
        for temporal in (False, True):
            for waiting in (False, True):
                for ordinary in (False, True):
                    self.assertEqual(cpp_expression(simulation, timelapse_held=waiting,
                        ordinary=ordinary, **{"scenario_config.temporal_audit": temporal}),
                        not waiting and not temporal and ordinary)
                    for benchmark in (False, True):
                        self.assertEqual(cpp_expression(advancement, timelapse_held=waiting,
                            g_rb_active=benchmark, simulate_frame=ordinary,
                            **{"scenario_config.temporal_audit": temporal}),
                            not waiting and not temporal and (not benchmark or ordinary))
        install = self.main.index("BuildTemporalAuditWeatherSchedule(*scenario_config.temporal_audit)")
        self.assertLess(install, self.main.index("gameSession->SetRequiredClientAssets("))
        self.assertIn("temporal_weather_ready = gameSession->SetWeatherSchedule(schedule);", self.main)
        self.assertIn("return WorldVisualSweepWeatherSchedule(audit.plan);", self.config)
        self.assertIn("graphics_ready = graphics_ready && temporal_weather_ready;", self.main)
        renderer = compact(block(self.main, "factory.start_renderer ="))
        self.assertLess(renderer.index("graphics_ready = graphics_ready && temporal_weather_ready;"),
                        renderer.index("if (!graphics_ready || !renderPipeline.startup("))
        begin = block(self.backend, "bool begin(")
        for guard in ("TemporalSweepClockMatches(", "!session.IsSimulationTickBoundary()",
                      "!pipeline.capture_diagnostics_enabled()", "BuildTemporalAuditWeatherSchedule(audit)"):
            self.assertIn(guard, begin)
        self.assertIn("camera.Position = glm::vec3(spawn.x, spawn.y + 1.8f, spawn.z);", begin)
        self.assertIn("camera.Yaw = -90.0f;", begin)
        self.assertIn("camera.Pitch = -10.0f;", begin)

    def test_tick_weather_and_continuity_wiring(self):
        tick = block(self.backend, "bool advance_simulation(")
        ordered = ("GetPhysicsSystem()->update(", "session.TickSimulation(delta, true)",
                   "GetWorldSystem()->update(", "GetWorldSystem()->sync_water_authority();")
        positions = [tick.index(token) for token in ordered]
        self.assertEqual(positions, sorted(positions))
        self.assertEqual(tick.count("TickSimulation("), 1)
        self.assertIn("session.TickSimulation(delta, true) != 1", tick)
        self.assertIn("actual_tick() != step.simulation_tick", tick)
        self.assertIn("session.GetRegionSchedulerFault()", tick)
        adapter = compact(block(self.seam, "bool advance_tick("))
        self.assertIn("return backend_.advance_simulation(step) && "
                      "backend_.weather_ready(step.simulation_tick);", adapter)
        weather = compact(block(self.backend, "bool weather_ready("))
        self.assertIn("weather != nullptr && weather->last_tick() == tick", weather)
        prepare = compact(block(self.seam, "bool prepare_render("))
        self.assertIn("backend_.weather_ready(step.simulation_tick) && backend_.apply_weather(step)",
                      prepare)
        complete = compact(block(self.seam, "bool complete_render("))
        self.assertIn("backend_.weather_ready(step.simulation_tick) && backend_.render_completed(",
                      complete)
        self.assertNotIn("clear_emitters", self.backend)
        self.assertNotIn("CreateWorld", self.backend)
        self.assertIn("weather->SampleAt(camera.Position)", self.backend)
        self.assertIn("particles->set_precipitation(", self.backend)

    def test_collision_preparation_precedes_all_advancement_and_refuses_visibly(self):
        tick = compact(block(self.backend, "bool advance_simulation("))
        barrier = "if (!session.GetPhysicsSystem()->prepare_simulation_collisions({}, step.simulation_tick))"
        refusal = compact(block(tick[tick.index(barrier) + len(barrier):], ""))
        self.assertIn('LUMINUMBRA_CORE_ERROR("Temporal sweep collision preparation failed at tick {}", '
                      'step.simulation_tick);', refusal)
        self.assertTrue(refusal.endswith("return false;"))
        for side_effect in ("session.SetLocalPlayerSimulationPosition(",
                            "GetPhysicsSystem()->update(", "session.TickSimulation(",
                            "GetWorldSystem()->update(", "GetWorldSystem()->sync_water_authority("):
            self.assertLess(tick.index(barrier), tick.index(side_effect))
            self.assertNotIn(side_effect, refusal)
        self.assertEqual(tick.count("prepare_simulation_collisions("), 1)
        sequence = read(CLIENT / "rendering/TemporalSweep.h")
        self.assertIn("success = transport.advance_tick(command);", sequence)
        self.assertIn("sequence.acknowledge(transport.actual_tick(), success, ready, output.bytes);",
                      sequence)
        self.assertIn("return std::string(sequence.refusal());", sequence)
        drive = block(self.capture, "bool ScenarioRunnerImpl::driveTemporalAudit()")
        self.assertIn("return transport.advance_tick(step);", drive)
        self.assertIn("DriveTemporalAuditTicks(", drive)
        dispatch = block(self.capture, "void ScenarioRunnerImpl::onPostRenderCapture(")
        self.assertIn('LUMINUMBRA_CORE_ERROR("Temporal sweep refused: {}", refusal);', dispatch)
        self.assertIn("refuseScenarioCapture(temporal_sequence->refusal())", dispatch)

    def test_render_keeps_session_calendar_binding_through_explicit_tod(self):
        pins = block(self.capture, "void ScenarioRunnerImpl::onPreRenderCapturePins()")
        ordered = ("transport.prepare_render(command)", "gameSession->GetRenderCalendar()",
                   "clock.solar_phase_from_day_phase(command.day_phase)",
                   "renderPipeline.set_time_of_day(tod)")
        positions = [pins.index(token) for token in ordered]
        self.assertEqual(positions, sorted(positions))
        binding = block(self.main, "if (gameSession->ActiveRegionsEnabled() || scenario_config.temporal_audit)")
        self.assertIn("renderPipeline.set_world_clock(gameSession->GetWorldClock());", binding)
        self.assertLess(self.main.index("renderPipeline.set_world_clock(gameSession->GetWorldClock());"),
                        self.main.index("scenario_runner->onPreRenderCapturePins();"))
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        explicit_tod = block(pipeline, "void RenderPipeline::set_time_of_day(")
        self.assertNotIn("m_worldClock", explicit_tod)
        season = compact(block(pipeline, "void RenderPipeline::update_time_of_day("))
        self.assertIn("m_worldClock ? Rendering::ComputeSeason(*m_worldClock)", season)

    def test_completed_frame_phase_and_output_failures(self):
        drive = compact(block(self.capture, "bool ScenarioRunnerImpl::driveTemporalAudit()"))
        self.assertIn("if (scenario_config.temporal_presentation_delta > 0) { ++presentation_frames; }",
                      drive)
        self.assertIn("presentation_clock().set_capture_tick(presentation_frames, 60);", drive)
        complete = compact(block(self.backend, "bool render_completed("))
        self.assertIn("actual_tick() != step.simulation_tick", complete)
        self.assertIn("Rendering::Rhi::capture_error()", complete)
        adapter = read(CLIENT / "rendering/rhi/gl/ReadPixels.cpp")
        self.assertEqual(compact(block(adapter, "bool capture_error(")),
                         "if (without_opengl()) return !current_device().loss().empty(); "
                         "return glGetError() != GL_NO_ERROR;")
        self.assertIn("width != kCapturePinnedWidth", complete)
        self.assertIn("height != kCapturePinnedHeight", complete)
        self.assertIn("heartbeat->fetch_add(1, std::memory_order_relaxed);", complete)
        self.assertNotIn("TickSimulation", complete)
        self.assertNotIn("steady_clock", self.backend)
        capture = compact(block(self.backend, "capture(const"))
        for field in ("simulation_tick", "sub_tick_60", "frame_index", "control"):
            self.assertIn(f"audit.completed->{field} != step.{field}", capture)
        self.assertLess(capture.index("writeScenarioBackbuffer("),
                        capture.index("acknowledgeCaptureFiles("))
        for suffix in (".albedo.pfm", ".normal.pfm", ".depth.pfm", ".material.pfm",
                       ".ids.bin", ".draws.json", ".diagnostics.json", ".probe-"):
            self.assertIn(suffix, capture)
        self.assertIn("CaptureManifestPath(path)", capture)
        self.assertIn("Rendering::Rhi::capture_error()", capture)
        self.assertLess(self.main.index("scenario_runner->onPostRenderCapture(deltaTime)"),
                        self.main.rindex("window_host.present()"))

    def test_sequence_publication_and_still_dispatch(self):
        begin = compact(block(self.backend, "bool begin("))
        self.assertIn("if (!std::filesystem::create_directory(output, error) || error) "
                      "{ return false; }", begin)
        self.assertLess(begin.index("TemporalSweepClockMatches("), begin.index("create_directory("))
        self.assertLess(begin.index("create_directory(output, error)"), begin.index("camera.Yaw ="))
        publish = compact(block(self.backend, "publish(const"))
        self.assertIn('audit.sequence->publishCompletionManifest(output / "sequence.json")', publish)
        run = block(self.seam, "std::string RunWorldVisualTemporalSweep(RuntimeTemporalAudit&")
        self.assertIn("transport.complete_render(", run)
        self.assertIn("transport.capture(command)", run)
        self.assertIn("transport.publish(command)", run)
        self.assertIn("sequence.acknowledge(transport.actual_tick(), true, ready)", run)
        dispatch = block(self.capture, "void ScenarioRunnerImpl::onPostRenderCapture(")
        self.assertRegex(compact(dispatch), r"RunWorldVisualTemporalSweep\(\s*\*scenario_config.temporal_audit")
        self.assertIn("temporal_sequence->complete()", dispatch)
        still = block(self.capture, "void ScenarioRunnerImpl::onPreRenderWorldSweep()")
        self.assertEqual(still.count("RunWorldVisualSweep(deps)"), 1)
        self.assertNotIn("temporal_audit_plan", still)
        self.assertNotIn("RunWorldVisualTemporalSweep", still)


class WorldVisualSweepWiring(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.sweep = read(CLIENT / "core/scenarios/WorldVisualSweep.cpp")
        cls.capture = block(read(CLIENT / "core/ScenarioRunnerCapture.cpp"),
                            "void ScenarioRunnerImpl::onPreRenderWorldSweep()")

    def test_native_band_measurements_and_water_audit_use_existing_readback(self):
        main = read(CLIENT / "main_client.cpp")
        for text in ("HorizonRowFromTop(", "const auto capture_observation =", "glm::radians(static_cast<double>(capture_observation.vertical_fov_degrees))",
                     "static_cast<double>(capture_observation.forward[1])", "MeasureHorizonGlow(px, vw, vh, horizon_row)",
                     "MeasureHorizonRowStep(px, vw, vh, horizon_row)",
                     "health.sky_band_mean_luminance * 255.0",
                     "metrics.set_horizon_band(vw, vh, glow, row_step);",
                     "renderPipeline.measure_water_horizon(eye)", "capture_observation.position[1]",
                     "metrics.water_mesh_horizon = water;", "if (water.unaudited_chunks != 0)",
                     'mark_unmeasured("water mesh audit incomplete")',
                     "renderPipeline.set_water_mesh_audit(capture_verdict != nullptr)"):
            self.assertIn(re.sub(r"\s+", "", text), re.sub(r"\s+", "", main))
        verdict_header = re.sub(r"\s+", "", read(CLIENT / "rendering/CaptureVerdict.h"))
        self.assertIn("voidset_horizon_band(intwidth,intheight,constHorizonGlowFrame&glow,"
                      "constHorizonRowStepMetrics&row_step);", verdict_header)
        verdict_source = read(CLIENT / "rendering/CaptureVerdict.cpp")
        setter = block(verdict_source, "void CaptureVerdictFrame::set_horizon_band(")
        for text in ("!SkyBandDimensionsSupported(width, height)",
                     "sun_elevation_degrees < kSkyBandNightSunElevationDegrees",
                     "(!glow.judged || !row_step.judged)", "horizon_band_unjudged =",
                     "glow.judged ?", "row_step.judged ?"):
            self.assertIn(re.sub(r"\s+", "", text), re.sub(r"\s+", "", setter))
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        storage = read(CLIENT / "rendering/rhi/gl/SceneStorage.cpp")
        schedule = block(pipeline, "void RenderPipeline::upload_water_mesh(")
        self.assertIn("m_scene.upload_water_mesh(", schedule)
        self.assertIn("m_water_mesh_audit", schedule)
        upload = block(storage, "void SceneStorage::upload_water_mesh(")
        header = read(CLIENT / "rendering/RenderPipeline.h")
        self.assertIn("bool m_water_mesh_audit = false;", header)
        public_api = header.split("class RenderPipeline {", 1)[1].split("private:", 1)[0]
        self.assertIn("measure_water_horizon", public_api)
        self.assertIn("set_water_mesh_audit", public_api)
        self.assertIn("auto& renderPipeline = *render_pipeline_owner; "
                      "renderPipeline.set_water_mesh_audit(capture_verdict != nullptr);", compact(main))
        self.assertIn("if (audit)", upload)
        self.assertIn("SummarizeWaterMesh(payload.vertices, payload.indices, origin)", compact(upload))
        self.assertIn("glm::vec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z)", compact(upload))
        self.assertIn("data.water_mesh_summary = std::move(summary)", upload)
        self.assertIn("recycle_water(std::move(previous))", upload)
        measure = block(pipeline, "WaterMeshHorizonFrame RenderPipeline::measure_water_horizon(")
        self.assertIn("if (!data.water_mesh_summary.has_value())", measure)
        self.assertIn("++result.unaudited_chunks;", measure)
        unload = block(pipeline, "void RenderPipeline::unload_water_resources(")
        self.assertIn("m_scene.unload_water(chunk_id)", unload)
        self.assertIn("recycle_water(", block(storage, "void SceneStorage::unload_water("))
        self.assertIn("data.water_mesh_summary.reset()", block(storage, "void SceneStorage::recycle_water("))
        for text in ("MeasureHorizonRowStep(pixels, fb_w, fb_h, fb_h * 0.5)",
                     "MeasureAuroraColumnSteps(pixels, fb_w, fb_h)",
                     'failures.push_back("horizon_row_step:" + c.file)',
                     'failures.push_back("horizon_bright_band:" + c.file)',
                     'failures.push_back("aurora_panel_steps:" + c.file)',
                     '"horizon_row_step_excess"', '"horizon_bright_band_excess"',
                     '"aurora_column_step_excess"', '"aurora_worst_column_fraction"'):
            self.assertIn(re.sub(r"\s+", "", text), re.sub(r"\s+", "", self.sweep))

    def test_produced_sweep_cells_fail_when_expected_deck_metrics_are_unjudged(self):
        source = re.sub(r"\s+", "", compact(self.sweep))
        self.assertIn("if(c.produced&&SkyDeckMissed(c.deck,c.storm,c.angle,c.cloud_coverage))"
                      '{failures.push_back("sky_deck_unjudged:"+c.file);}', source)

    def test_model_detail_detector_uses_the_settled_cell_and_fails_the_sweep(self):
        capture = block(self.sweep, "if (ok && fb_w > 0 && fb_h > 0)")
        self.assertIn("pipeline->get_last_render_pass_stats()", capture)
        self.assertIn("cell.model_detail = stats.model_detail;", capture)
        self.assertIn('{"model_detail", c.model_detail}', self.sweep)
        for name in ("gbuffer", "glass"):
            failure = block(self.sweep, f"if (c.produced && c.model_detail.{name}.over_budget())")
            self.assertIn(f'failures.push_back("triangles_per_visible_instance:{name}:" + c.file)',
                          failure)
        self.assertIn("const bool passed = failures.empty() && produced == cells.size();", self.sweep)
        self.assertIn("return passed && manifest_written;", self.sweep)

    def test_sweep_streams_at_camera_until_residency_with_water_initialization(self):
        main = read(CLIENT / "main_client.cpp")
        anchored = main.split("const bool cam_anchored =", 1)[1].split(";", 1)[0]
        self.assertIn("scenario_config.world_visual_sweep()", anchored)
        callback = block(self.capture, "deps.render_and_read =")
        update = compact(block(callback, "if (stream_world)"))
        self.assertIn("Luminumbra::Vec3(g_camera->Position)", update)
        # The existing live update seeds newly streamed water; paused updates do not.
        self.assertIn("gameSession->GetPhysicsSystem());", update)
        self.assertNotIn("TickSimulation", callback)
        self.assertNotIn("sweep_stream_frames", callback)
        self.assertIn("deps.readiness_timeout_seconds = scenario_config.readiness_timeout_seconds;",
                      self.capture)
        self.assertIn("settle_uploads(", callback)
        self.assertIn("UploadPresentation::Settled", callback)
        self.assertIn("deps.render_and_read(pixels, fb_w, fb_h, false, "
                      "i + 1 == settle_frames ? attribution_dir : std::filesystem::path{})",
                      compact(self.sweep))

    def test_warmup_requires_complete_terrain_lod0_and_water(self):
        terrain = re.search(r"const bool terrain_ready =\s*([^;]+);", self.sweep)
        self.assertIsNotNone(terrain, "warmup must test measured terrain residency")
        expression = terrain.group(1)
        ready = {"warmup_frames": 28, "coverage.near_field_renderable": True,
                 "coverage.ready_surface_chunks": 625, "coverage.expected_surface_chunks": 625,
                 "coverage.pending_lod_chunks": 0, "near_coverage.expected_surface_chunks": 49,
                 "near_coverage.lod_counts[0]": 49}
        cases = [(None, None, True), ("warmup_frames", 27, False),
                 ("coverage.near_field_renderable", False, False),
                 ("coverage.ready_surface_chunks", 624, False),
                 ("coverage.pending_lod_chunks", 1, False),
                 ("near_coverage.lod_counts[0]", 0, False),
                 ("near_coverage.lod_counts[0]", 48, False),
                 ("near_coverage.expected_surface_chunks", 0, False)]
        for field, value, expected in cases:
            with self.subTest(field=field):
                inputs = dict(ready)
                if field is not None:
                    inputs[field] = value
                self.assertEqual(cpp_expression(expression, **inputs), expected)
        loop = block(self.sweep, "while (!streaming_ready")
        self.assertIn("get_camera_local_coverage_stats(anchor, 12)", loop)
        self.assertIn("get_camera_local_coverage_stats(anchor, 3)", loop)
        self.assertIn("deps.render_and_read(pixels, fb_w, fb_h, true, std::filesystem::path())", loop)
        self.assertIn("return false;", block(loop, "if (!deps.render_and_read(pixels, fb_w, fb_h, true, std::filesystem::path())"))
        water = block(loop, "if (terrain_ready)")
        self.assertIn("get_last_render_pass_stats()", water)
        self.assertIn("water_indices_drawn = stats.water_indices_drawn;", water)
        predicate = re.search(r"streaming_ready = ([^;]+);", water).group(1)
        for draws in (0, 1):
            for count in (0, 3, 47172):
                self.assertEqual(cpp_expression(predicate, water_indices_drawn=count,
                                                **{"stats.water_draws": draws}),
                                 draws > 0 and count > 0)
        self.assertIn("AimCameraAt(camera, water_target.focus);",
                      self.sweep.split("const auto readiness_deadline", 1)[0])

    def test_expired_or_invalid_warmup_cannot_capture_cells(self):
        run = block(self.sweep, "bool RunWorldVisualSweep(")
        guard = run.split("if (", 1)[1].split(") {", 1)[0]
        self.assertIn("deps.readiness_timeout_seconds <= 0", guard)
        self.assertIn("return false;", block(self.sweep, "if (deps.game_session"))
        condition = re.search(r"while \(([^\n]+)\) \{", self.sweep).group(1)
        condition = condition.replace("std::chrono::steady_clock::now()", "now")
        for ready, now, expected in ((False, 119, True), (False, 120, False),
                                     (False, 121, False), (True, 119, False)):
            self.assertEqual(cpp_expression(condition, streaming_ready=ready, now=now,
                                            readiness_deadline=120), expected)
        refused = block(self.sweep, "if (!streaming_ready)")
        self.assertIn("return false;", refused)
        self.assertLess(self.sweep.index("if (!streaming_ready)"),
                        self.sweep.index("for (const SeasonPin& season"))
        self.assertIn("std::chrono::seconds(deps.readiness_timeout_seconds)", self.sweep)

    def test_water_cells_require_drawn_geometry_even_with_blue_sky_pixels(self):
        gate = re.search(r"if \((c.water_aimed && \(c.water_draws[^\n]+)\) \{", self.sweep)
        self.assertIsNotNone(gate, "water presence must reject cells without submitted water")
        predicate = gate.group(1)
        for aimed in (False, True):
            for draws, indices in ((0, 0), (1, 0), (0, 3), (1, 3)):
                self.assertEqual(cpp_expression(predicate, **{
                    "c.water_aimed": aimed, "c.water_draws": draws,
                    "c.water_indices_drawn": indices}), aimed and (draws == 0 or indices == 0))
        for field in ("water_draws", "water_indices_drawn"):
            self.assertIn(f"cell.{field} = stats.{field};", self.sweep)
            self.assertIn(f'{{"{field}", c.{field}}}', self.sweep)
        # Presence is depth-tested and colour independent; submission remains required.
        self.assertIn("c.water_aimed && c.visible_water_pixels == 0", self.sweep)
        self.assertIn("c.water_aimed && !c.water_mask_valid", self.sweep)
        self.assertIn('manifest["warmup_water_indices_drawn"] = water_indices_drawn;', self.sweep)

    def test_water_target_is_local_and_absence_refuses_the_sweep(self):
        self.assertNotIn("FindWaterVisualCameraTarget(game_session)", self.sweep)
        self.assertIn("anchor(168.0f, 10.0505952835083f, -40.0f)", self.sweep)
        helper = read(CLIENT / "rendering/WaterVisibility.h")
        search = block(helper, "FindWaterVisibilityTarget(")
        self.assertIn("for (int dz = -96; dz <= 96; dz += 16)", search)
        self.assertIn("for (int dx = -96; dx <= 96; dx += 16)", search)
        self.assertIn("for (int step = 0; step <= 32 && clear; ++step)", search)
        self.assertIn("h < sea_level - 0.5f", search)
        self.assertIn("h < point.y - 0.5f", search)
        self.assertIn("std::isfinite(h)", search)
        self.assertIn("result = {.found = true, .eye = eye, .focus = focus};", search)
        self.assertIn("FindWaterVisibilityTarget(", self.sweep)
        self.assertIn("camera->Position = water_target.eye;", self.sweep)
        verify = block(self.sweep, "if (!target_rendered || !target_mask_written")
        self.assertIn("return false;", verify)
        self.assertIn("pipeline->water_visibility_mask());", self.sweep)
        self.assertIn("const bool target_rendered = render_settled(3, {});", self.sweep)
        self.assertIn("pipeline->water_visibility_mask().visible_pixels_in_target() == 0", self.sweep)
        self.assertIn("return false;", block(self.sweep, "if (!water_target.found)"))
        self.assertLess(self.sweep.index("if (!water_target.found)"),
                        self.sweep.index("// --- run the matrix"))

    def test_water_presence_refuses_empty_target_even_with_geometry_or_sky_hue(self):
        condition = re.search(r"if \((c.water_aimed && c.visible_water_pixels[^)]+)\)",
                              self.sweep).group(1)
        for aimed, visible, expected in ((True, 0, True), (True, 1, False),
                                         (False, 0, False), (False, 1, False)):
            self.assertEqual(cpp_expression(condition, **{
                "c.water_aimed": aimed, "c.visible_water_pixels": visible}), expected)
        invalid = block(self.sweep, "if (c.water_aimed && !c.water_mask_valid)")
        self.assertIn('failures.push_back("missing_water_mask:" + c.file);', invalid)
        self.assertIn("WriteSweepWaterMask(deps.artifact_dir / cell.water_mask_file, mask)",
                      compact(self.sweep))
        self.assertIn("return passed && manifest_written;", self.sweep)

    def test_water_target_rejects_every_invalid_patch_and_sight_line(self):
        search = block(read(CLIENT / "rendering/WaterVisibility.h"), "FindWaterVisibilityTarget(")
        assignments = re.findall(r"clear = (std::isfinite[^;]+);", search)
        self.assertEqual(len(assignments), 2)
        for expression, limit in zip(assignments, (0.0, 10.0)):
            expression = expression.replace("std::isfinite(h)", "finite").replace("0.5f", "0.5")
            for height, finite in ((limit - 1, True), (limit - 0.5, True),
                                   (limit, True), (limit - 1, False)):
                self.assertEqual(cpp_expression(expression, finite=finite, h=height,
                                                sea_level=limit, **{"point.y": limit}),
                                 finite and height < limit - 0.5)
        selected = re.search(r"if \(([^()]+)\) \{\s*nearest = distance;", search).group(1)
        for clear in (False, True):
            self.assertEqual(cpp_expression(selected, clear=clear), clear)
        self.assertIn("WaterVisibilityTarget result;", search)
        self.assertIn("return result;", search)
        self.assertIn("bool found = false;", read(CLIENT / "rendering/WaterVisibility.h"))

    def test_water_visibility_uses_surviving_alpha_not_blue_or_warm_rgb(self):
        helper = read(CLIENT / "rendering/WaterVisibility.h")
        conversion = block(helper, "static WaterVisibilityMask FromRgba(")
        predicate = re.search(r"result.pixels\[i\] = (.*?) \? 255 : 0;", conversion).group(1)
        for label, rgb, alpha, expected in (
                ("blue water", (20, 100, 200), 150, True),
                ("warm water", (220, 90, 20), 150, True),
                ("blue sky", (20, 100, 200), 0, False),
                ("occluded water", (0, 0, 0), 0, False)):
            with self.subTest(label=label):
                self.assertEqual(cpp_expression(predicate, alpha=alpha,
                                                r=rgb[0], g=rgb[1], b=rgb[2]), expected)
        self.assertIn("rgba[i * 4u + 3u]", conversion)
        self.assertIn("rgba.size() != count * 4u", conversion)
        roi = block(helper, "std::uint64_t visible_pixels_in_target() const")
        self.assertIn("if (!valid())", roi)
        self.assertIn("y = height / 4; y < height - height / 4", roi)
        self.assertIn("x = width / 4; x < width - width / 4", roi)
        self.assertIn("WaterVisibilityMask::FromRgba(width, height, rgba)",
                      read(CLIENT / "rendering/rhi/gl/WaterDraw.cpp"))

    def test_water_mask_sizes_refuse_both_invalid_axes_before_arithmetic(self):
        helper = read(CLIENT / "rendering/WaterVisibility.h")
        expression = re.search(r"return ([^;]+);", block(helper, "static bool valid_size(")).group(1)
        for axis in ("w", "h"):
            expression = expression.replace(f"static_cast<std::size_t>({axis})", axis)
        for w, h, expected in ((0, 8, False), (8, 0, False), (-1, 8, False),
                                (8, -1, False), (3, 8, False), (8, 3, False),
                                (4, 4, True), (4096, 4096, True),
                                (4097, 8, False), (8, 4097, False)):
            with self.subTest(w=w, h=h):
                self.assertEqual(cpp_expression(expression, w=w, h=h, kMaxPixels=4096 * 4096),
                                 expected)

    def test_water_draw_and_visibility_replay_refuse_unrepresentable_counts(self):
        source = read(CLIENT / "rendering/rhi/gl/WaterDraw.cpp")
        guard = block(source, "GLsizei WaterElementCount(")
        condition = re.search(r"if \((.*?)\) \{", guard).group(1)
        condition = condition.replace("static_cast<u32>(std::numeric_limits<GLsizei>::max())", "limit")
        for count in (0, 1, 2147483647, 2147483648, 4294967295):
            self.assertEqual(cpp_expression(condition, count=count, limit=2147483647),
                             count > 2147483647)
        self.assertIn("return 0;", guard)
        # The preflight and shared submission loop must agree. The replay must
        # not publish a second set of contributor identities or counters.
        self.assertEqual(source.count("WaterElementCount(item.element_count)"), 2)
        loop = block(source, "WaterDrawStats submit(")
        self.assertIn("continue;", block(loop, "if (count == 0)"))
        self.assertIn("glDrawElements", loop)
        self.assertIn("result.stats = submit(draw.resources, draw.items, model_location, draw.attribute)", source)
        self.assertIn("submit(draw.resources, draw.items, model_location, nullptr)", block(source, "WaterVisibilityMask capture_visibility("))

    def test_water_visibility_replays_shipping_shader_and_exact_depth_only_when_requested(self):
        source = read(CLIENT / "rendering/passes/WaterPass.cpp")
        execute = block(source, "WaterPass::execute(")
        self.assertIn("m_visibility_mask = {};", execute)
        self.assertIn(".capture_visibility = capture_visibility_requested && !ctx.frozen_replay", execute)
        self.assertIn("ctx.fullscreen.scene.depth", execute)
        self.assertIn(".depth = scene.depth", execute)
        self.assertIn("m_visibility_mask = std::move(result.visibility)", execute)
        adapter = read(CLIENT / "rendering/rhi/gl/WaterDraw.cpp")
        begin = block(adapter, "void begin_water(")
        self.assertIn("glEnable(GL_DEPTH_TEST)", begin)
        self.assertIn("glDepthFunc(GL_GREATER)", begin)
        self.assertIn("glDepthMask(GL_FALSE)", begin)
        draw = compact(block(adapter, "WaterResult Gl::draw_water("))
        self.assertIn("Resources::name(draw.resources, draw.depth)", draw)
        self.assertIn("if (draw.capture_visibility) result.visibility = capture_visibility(draw, depth, model_location)", draw)
        self.assertLess(draw.index("begin_water();"), draw.index("capture_visibility("))
        self.assertLess(draw.index("capture_visibility("), draw.index("end_water();"))
        capture = block(adapter, "WaterVisibilityMask capture_visibility(")
        self.assertIn("glNamedFramebufferRenderbuffer(fbo, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth)", compact(capture))
        self.assertNotIn("glDisable(GL_DEPTH_TEST)", capture)
        self.assertNotIn("glDepthMask(GL_TRUE)", capture)
        self.assertNotIn("glUseProgram", capture)
        self.assertIn("for (const auto& item : items)", block(adapter, "WaterDrawStats submit("))
        self.assertIn("glClearTexImage(color, 0, GL_RGBA, GL_FLOAT, zero)", capture)
        self.assertIn("complete = read_pixels(ColorAttachment{draw.resources, target}", capture)
        self.assertIn("PixelFormat::RGBA8", capture)
        readback = block(read(CLIENT / "rendering/rhi/gl/ReadPixels.cpp"), "bool read_pixels(")
        self.assertIn("glGetError() == GL_NO_ERROR", readback)
        self.assertIn("glReadPixels", readback)
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        water = block(pipeline, "void RenderPipeline::execute_stage_water(")
        self.assertIn("water_ctx, water_input, camera, m_water_visibility_capture_enabled", compact(water))
        self.assertIn("m_scene.populate_fullscreen(ctx)", compact(block(
            pipeline, "RenderContext RenderPipeline::make_water_context(")))
        gate = read(ROOT / "tools/gates/validate-engine-frontier.ps1")
        water_gate = gate.split("$waterCells =", 1)[1].split("# No rain", 1)[0]
        self.assertIn("$cell.visible_water_pixels -lt 1", water_gate)
        self.assertIn("$cell.water_mask_valid", water_gate)
        self.assertIn("Assert-PpmArtifact -Path $cell.water_mask_file", water_gate)
        self.assertNotIn("$cell.water_like_pixels", water_gate)

    def test_rain_pool_is_reset_for_every_cell_not_just_clear_weather(self):
        weather = block(self.sweep, "const auto apply_weather =")
        prefix = weather.split("if (storm)", 1)[0]
        self.assertIn("if (particles != nullptr)", prefix)
        self.assertIn("particles->clear_emitters();", block(prefix, "if (particles != nullptr)"))
        self.assertEqual(weather.count("clear_emitters();"), 1)
        self.assertIn("particles->add_emitter(", block(weather, "if (storm)"))
        self.assertNotIn("set_emitter_origin", weather)
        self.assertNotIn("rain_emitter", weather)
        self.assertIn("cell.particles_drawn = stats.particles_drawn;", self.sweep)
        # This is a frame occupancy snapshot, not a monotonic counter to subtract.
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        self.assertIn("m_last_render_pass_stats = {};", block(pipeline, "void RenderPipeline::prepare_frame("))
        particle = block(read(CLIENT / "rendering/passes/ParticlePass.cpp"),
                         "ParticlePass::execute(")
        self.assertIn("return m_frame_instance_count;", particle)

    def test_capture_and_analysis_refuse_partial_or_unaddressable_rgb_buffers(self):
        callback = block(self.capture, "deps.render_and_read =")
        measure = block(self.sweep, "void MeasureSweepFrame(")
        self.assertIn("!Rendering::Rhi::read_backbuffer_rgb8(window_host, w, h, out_pixels)", callback)
        adapter = block(read(CLIENT / "rendering/rhi/gl/ReadPixels.cpp"),
                        "bool read_backbuffer_rgb8(")
        self.assertIn("if (!CapturePixelBytes(width, height, 3, bytes) || "
                      "bytes > destination.max_size()) return false;", compact(adapter))
        self.assertLess(adapter.index("destination.max_size()"), adapter.index("destination.resize("))
        checked = re.search(r"if \(([^{}]+pixels.size[^{}]+)\) \{", measure)
        self.assertIsNotNone(checked, "RGB storage must be checked before multiplication")
        guard = checked.group(1).replace("static_cast<std::size_t>(width)", "width")
        guard = guard.replace("static_cast<std::size_t>(height)", "height").replace("3u", "3")
        for w, h, n, refused in ((0, 2, 12, True), (2, 0, 12, True),
                                  (-1, 2, 12, True), (2, -1, 12, True),
                                  (2, 2, 0, True), (2, 2, 11, True),
                                  (2, 2, 12, False), (2, 2, 13, False),
                                  (2**31-1, 2**31-1, 2**64-1, False),
                                  (2**31-1, 2**31-1, 2**63-1, True)):
            self.assertEqual(cpp_expression(guard, **{"width": w, "height": h, "pixels.size()": n}),
                             refused)


class ParticleContributorTests(unittest.TestCase):
    def test_original_particle_batch_uses_the_shared_forward_transaction(self):
        source = read(CLIENT / "rendering/passes/ParticlePass.cpp")
        host = block(source, "ParticlePass::execute(")
        self.assertLess(host.index("if (!ctx.fullscreen.scene.target)"), host.index("graphics().draw_particles("))
        self.assertLess(host.index("m_frame_instance_count == 0"), host.index("graphics().draw_particles("))
        self.assertIn(".ring = m_ring_cursor", host)
        self.assertIn(".count = m_frame_instance_count", host)
        draw = block(read(CLIENT / "rendering/rhi/gl/ParticleDraw.cpp"), "bool Gl::draw_particles(")
        setup = block(draw, "if (auto* capture = GBufferDiagnosticCapture::Current())")
        self.assertIn("diagnostic_attachment.emplace(target, color,", setup)
        self.assertIn("DiagnosticExtent{extent.width, extent.height}", setup)
        self.assertIn("program = capture->variant(draw.diagnostic_source, false)->handle()", setup)
        self.assertLess(draw.index("color_attachment(target, 0, extent, color)"),
                        draw.index("diagnostic_attachment.emplace("))
        attachment = block(read(CLIENT / "rendering/rhi/gl/ReadPixels.cpp"), "bool Gl::color_attachment(")
        for required in ("GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE", "kind == GL_TEXTURE ? name : 0",
                         "GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME"):
            self.assertIn(required, attachment)
        for required in ('.shader_variant = "magical_particles"', '.chunk = {}', '.lod = 0',
                         '.ownership = DiagnosticOwnership::Live', '.pass = DiagnosticPass::Forward',
                         '.provenance = DiagnosticProvenance::Mesh',
                         '.generated_mesh = "particles/instanced-billboards"'):
            self.assertIn(required, draw)
        self.assertLess(draw.index("diagnostic_attachment.emplace("), draw.index("bind_program(program)"))
        self.assertLess(draw.index("capture->write_current("), draw.index("AttributedGl::Submit("))
        self.assertEqual(draw.count("capture->write_current("), 1)
        self.assertEqual(draw.count("AttributedGl::Submit("), 1)
        compact_draw = re.sub(r"\s+", "", draw)
        self.assertIn("glDrawArraysInstanced,geometry_points?GLenum{GL_POINTS}:GLenum{GL_TRIANGLE_STRIP},"
                      "0,geometry_points?1:4,static_cast<GLsizei>(draw.count)",
                      compact_draw)
        # Both refusal paths keep the original identity but block publication.
        shared = read(CLIENT / "rendering/rhi/gl/DiagnosticTargets.cpp")
        current = block(shared, "void GBufferDiagnosticCapture::write_current(")
        self.assertIn("record_contributor();", block(current, "if (!state_->framebuffer)"))
        self.assertIn('constexpr std::string_view suffix = ":contributor_only";', current)
        self.assertIn("abort();", block(current, "const auto record_contributor ="))
        self.assertIn("record_contributor();", current[current.index("for (const auto& entry"):])
        self.assertIn("abort();", block(shared, "if (!state_->forward_targets)"))
        self.assertIn('unsupported("diagnostic_shader_variant_limit"', shared)
        self.assertIn('unsupported("diagnostic_shader_variant_unavailable"', shared)
        # All live particle kinds populate the same packed instance ring.
        for producer in ("set_precipitation(", "spawn_splash_burst(", "add_waterfall_spray(",
                         "update_ambient_motes(", "spawn_from_emitter("):
            self.assertIn(producer, source)
        self.assertIn("glBindVertexBuffer(0, storage->buffers[draw.ring], 0, sizeof(InstanceRecord))", draw)

    def test_capture_off_bytes_and_fragment_rejection_are_preserved(self):
        shader = read(ROOT / "res/shaders/magical_particles.frag")
        self.assertIn("layout (location = 6) out uvec4 gDiagnosticIds;", shader)
        self.assertEqual(shader.count("gDiagnosticIds = u_diagnosticIds;"), 1)
        self.assertEqual(shader.count("discard;"), 2)
        self.assertLess(shader.rindex("discard;"), shader.index("gDiagnosticIds ="))
        self.assertLess(shader.index("FragColor = finalColor;"), shader.index("gDiagnosticIds ="))
        for predicate, cases in (("shape <= 0.0", ((-1, True), (0, True), (0.5, False))),
                                  ("finalColor.a < 0.01", ((0, True), (0.009, True),
                                                          (0.01, False), (1, False)))):
            self.assertIn("discard;", block(shader, f"if ({predicate})"))
            name = predicate.split()[0]
            for value, expected in cases:
                self.assertEqual(cpp_expression(predicate, **{name: value}), expected)
        # Strip only diagnostic blocks, retaining the original color declaration.
        directive = "#ifdef LUMIN_DIAG_IDS\n"
        self.assertEqual(shader.count(directive), 2)
        while directive in shader:
            start = shader.index(directive)
            end = shader.index("#endif\n", start) + len("#endif\n")
            if "layout (location = 0)\n" not in shader[start:end] and shader[start-2:start] == "\n\n":
                start -= 1
            shader = shader[:start] + shader[end:]
        self.assertEqual(hashlib.sha256(shader.encode()).hexdigest(),
                         "b0d22aa4af604ff60d8828abaf02aae6da5033a034b12a61db7e952828a95605")
        host = block(read(CLIENT / "rendering/passes/ParticlePass.cpp"), "ParticlePass::execute(")
        draw = block(read(CLIENT / "rendering/rhi/gl/ParticleDraw.cpp"), "bool Gl::draw_particles(")
        branch = "if (auto* capture = GBufferDiagnosticCapture::Current())"
        for _ in range(2):
            start = draw.index(branch)
            contents = block(draw, branch)
            end = draw.index(contents, start) + len(contents) + 1
            draw = draw[:start] + draw[end:]
        original = re.sub(r"\s+", "", host + draw)
        # Only the lighting target uses particle coverage for the display grade.
        self.assertIn('apply_particle_blend(draw.target == draw.resources.fbo("lighting_fbo"));',
                      draw)
        self.assertEqual(hashlib.sha256(original.encode()).hexdigest(),
                         "15195bd15ca0a09d8310cadd63a1ff4d71b71e28b4c9aa0e0ca16045307f9dc1")

class WeatherOverlayContributorTests(unittest.TestCase):
    @staticmethod
    def draw():
        return block(read(CLIENT / "rendering/passes/SkyboxPass.cpp"),
                     "const glm::mat4& projection)")

    @staticmethod
    def fragment():
        return read(ROOT / "res/shaders/weather_system.frag")

    def test_original_composite_draw_writes_the_shared_contributor_plane(self):
        draw = self.draw()
        branch = "if (auto* capture = GBufferDiagnosticCapture::Current())"
        setup = block(draw, branch)
        attach = block(read(CLIENT / "rendering/rhi/gl/DrawResources.cpp"), "void attach_forward(")
        for required in ("GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE",
                         "GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME",
                         "if (attachment_type == GL_TEXTURE)",
                         "DiagnosticExtent{extent.width, extent.height}",
                         "diagnostic_attachment.emplace(framebuffer,"):
            self.assertIn(required, attach)
        self.assertIn("diagnostic_attachment, registry, scene.target, {ctx.internal_w(), ctx.internal_h()}", setup)
        self.assertLess(draw.index("if (!m_weather_shader"), draw.index(branch))
        self.assertLess(draw.index("if (!registry.valid(scene.target)"), draw.index(branch))
        self.assertLess(setup.index("Rhi::attach_forward("),
                        setup.index("draw_shader = capture->variant(draw_shader, false)"))
        for required in ('.shader_variant = "weather_overlay"', '.chunk = {}', '.lod = 0',
                         '.ownership = DiagnosticOwnership::Live', '.pass = DiagnosticPass::Forward',
                         '.provenance = DiagnosticProvenance::Mesh',
                         '.generated_mesh = "weather-overlay/fullscreen-quad"'):
            self.assertIn(required, draw)
        self.assertEqual(draw.count("capture->write_current("), 1)
        self.assertEqual(draw.count("graphics().draw_fullscreen("), 1)
        self.assertLess(draw.index("capture->write_current("), draw.index("graphics().draw_fullscreen("))
        self.assertIn(".write = Rhi::ParameterWriter(write)", draw)
        submit = block(read(CLIENT / "rendering/rhi/gl/GraphicsDevice.cpp"), "void submit(")
        self.assertLess(submit.index("draw.write(program)"), submit.index("AttributedGl::Submit("))
        self.assertIn("glDrawArrays", submit)
        self.assertIn("GL_TRIANGLE_STRIP", submit)
        self.assertIn("dome ? 36 : 4", submit)
        self.assertNotIn("weather_overlay_contributor_uninstrumented", draw)
        shared = read(CLIENT / "rendering/rhi/gl/DiagnosticTargets.cpp")
        current = block(shared, "void GBufferDiagnosticCapture::write_current(")
        # Both absent storage and an unavailable variant refuse publication.
        self.assertIn("record_contributor();", block(current, "if (!state_->framebuffer)"))
        self.assertIn("record_contributor();", current[current.index("for (const auto& entry"):])
        self.assertIn("abort();", block(current, "const auto record_contributor ="))
        self.assertIn('constexpr std::string_view suffix = ":contributor_only";', current)
        for reason in ("diagnostic_shader_variant_limit", "diagnostic_shader_variant_unavailable"):
            self.assertIn(f'unsupported("{reason}"', shared)

    def test_zero_alpha_preserves_identity_and_every_positive_alpha_writes(self):
        shader = self.fragment()
        tail = shader[shader.rindex("#ifdef LUMIN_DIAG_IDS\n") + len("#ifdef LUMIN_DIAG_IDS\n"):]
        tail = re.sub(r"//[^\n]*", "", tail).strip()
        # Interpret only the actual guarded shader statements, rejecting unmodeled
        # control flow. Synthetic output alphas exercise the defensive guard;
        # the shipping composite is opaque, as the separate byte pin verifies.
        match = re.fullmatch(r"if\s*\(([^()]*)\)\s*\{\s*discard;\s*\}\s*"
                             r"gDiagnosticIds = u_diagnosticIds;\s*#endif\s*}\s*", tail)
        self.assertIsNotNone(match, "zero-alpha discard must precede the only identity write")
        writer = (17, 4, 0, 513)
        for prior in ((0, 0, 0, 0), (3, 2, 1, 513)):
            for alpha in (-1.0, -0.0, 0.0, 1e-30, 0.01, 0.5, 1.0):
                with self.subTest(prior=prior, alpha=alpha):
                    discarded = cpp_expression(match[1], **{"FragColor.a": alpha})
                    result = prior if discarded else writer
                    self.assertEqual(result, prior if alpha <= 0.0 else writer)

    def test_production_alpha_and_discard_logic_and_capture_off_bytes_are_pinned(self):
        shader = self.fragment()
        self.assertIn("layout (location = 6) out uvec4 gDiagnosticIds;", shader)
        self.assertEqual(shader.count("gDiagnosticIds = u_diagnosticIds;"), 1)
        self.assertEqual(shader.count("discard;"), 1)
        self.assertIn("FragColor = vec4(finalColor, 1.0);", shader)
        self.assertLess(shader.index("FragColor = vec4(finalColor, 1.0);"), shader.index("discard;"))
        self.assertLess(shader.index("discard;"), shader.index("gDiagnosticIds ="))
        self.assertIn("if (FragColor.a <= 0.0) { discard; }", shader)
        directive = "#ifdef LUMIN_DIAG_IDS\n"
        self.assertEqual(shader.count(directive), 3)
        while directive in shader:
            start = shader.index(directive)
            end = shader.index("#endif\n", start) + len("#endif\n")
            if "layout (location = 0)\n" not in shader[start:end] and shader[start-2:start] == "\n\n":
                start -= 1
            shader = shader[:start] + shader[end:]
        self.assertNotIn("discard;", shader)
        self.assertEqual(hashlib.sha256(shader.encode()).hexdigest(),
                         "c037420b41a99fca706131615ac84b8b17026f3fc9d97429a75d9679975fa5e4")
        draw = self.draw()
        branch = "if (auto* capture = GBufferDiagnosticCapture::Current())"
        setup = draw.index("Shader* draw_shader = m_weather_shader.get();")
        contents = block(draw, branch)
        end = draw.index(contents) + len(contents) + 1
        draw = draw[:setup] + draw[end:]
        start = draw.index(branch)
        contents = block(draw, branch)
        end = draw.index(contents, start) + len(contents) + 1
        draw = draw[:start] + draw[end:]
        draw = draw.replace("draw_shader->", "m_weather_shader->")
        original = "{" + re.sub(r"\s+", "", draw) + "}"
        self.assertEqual(hashlib.sha256(original.encode()).hexdigest(),
                         "0b78c55fbdfb2f6749556d3b5b00abe46706f2daf69736fec130b711adeadd8c")

    def test_inactive_weather_and_missing_resources_skip_before_capture_setup(self):
        source = read(CLIENT / "rendering/passes/SkyboxPass.cpp")
        public = block(source, "void SkyboxPass::execute_weather_overlay(const RenderContext& ctx, const Camera& camera)")
        condition = re.search(r"if \((.*?)\) \{\s*return;", public, re.S)[1]
        self.assertIn("execute_weather_overlay(ctx, camera, projection);", public)
        self.assertNotIn("GBufferDiagnosticCapture", public)
        for weather_type in (0, 1, 2):
            for intensity in (-1.0, 0.0, 1e-30, 1.0):
                with self.subTest(weather_type=weather_type, intensity=intensity):
                    skipped = cpp_expression(condition.replace("0.0f", "0.0"), **{
                        "ctx.weather_type": weather_type, "WeatherType::None": 0,
                        "ctx.weather_intensity": intensity})
                    self.assertEqual(skipped, weather_type == 0 or intensity <= 0.0)
        draw = self.draw()
        guards = re.findall(r"if \((.*?)\)\s*(?:\{\s*)?return;", draw.split("Shader* draw_shader")[0], re.S)
        self.assertEqual(len(guards), 3)
        for registry in (False, True):
            self.assertEqual(cpp_expression(guards[1], **{"ctx.registry": registry}), not registry)
        for present in (False, True):
            for valid in (False, True):
                skipped = cpp_expression(guards[0], **{
                    "m_weather_shader": present, "m_weather_shader->IsValid()": valid})
                self.assertEqual(skipped, not present or not valid)
        for scene in (0, 1):
            for opaque in (0, 1):
                for quad in (0, 1):
                    skipped = cpp_expression(guards[2], **{
                        "registry.valid(scene.target)": scene, "registry.valid(scene.opaque)": opaque,
                        "registry.valid(quad)": quad, "depth": True, "registry.valid(depth)": True,
                        "inputs.normal": True, "registry.valid(inputs.normal)": True,
                        "inputs.position": True, "registry.valid(inputs.position)": True})
                    self.assertEqual(skipped, not (scene and opaque and quad))
        self.assertLess(draw.index(guards[2]), draw.index("GBufferDiagnosticCapture::Current()"))

    def test_capture_restores_program_and_attachment_state_including_unwind(self):
        source = read(CLIENT / "rendering/passes/SkyboxPass.cpp")
        restore = block(source, "struct WeatherProgramRestore")
        self.assertIn("const Shader* shader = nullptr;", restore)
        self.assertEqual(compact(block(restore, "~WeatherProgramRestore()")),
                         "if (shader) { shader->use(); }")
        draw = self.draw()
        setup = block(draw, "if (auto* capture = GBufferDiagnosticCapture::Current())")
        self.assertIn("diagnostic_program.shader = m_weather_shader.get();", setup)
        self.assertLess(draw.index("WeatherProgramRestore diagnostic_program;"),
                        draw.index("std::optional<GBufferDiagnosticAttachment> diagnostic_attachment;"))
        targets = read(CLIENT / "rendering/rhi/gl/DiagnosticTargets.cpp")
        detach = block(targets, "void GBufferDiagnosticCapture::detach_target()")
        for required in ("GL_COLOR_ATTACHMENT6, GL_TEXTURE_2D, 0, 0",
                         "glDrawBuffers(state_->buffer_count, state_->buffers.data())",
                         "glColorMaski(6,", "static_cast<GLuint>(saved_framebuffer)"):
            self.assertIn(required, detach)
        attach = block(targets, "bool GBufferDiagnosticCapture::attach_target(")
        self.assertIn("detach_target();", block(attach, "if (!complete)"))
        self.assertIn("targets.extent().width != extent.width", attach)
        self.assertIn("targets.extent().height != extent.height", attach)
        self.assertEqual(attach.count("glClearTexImage("), 1)
        self.assertIn("glClearTexImage(", block(attach, "if (!already_captured)"))


class TreeImpostorCoverageWiringTest(unittest.TestCase):
    def test_both_bake_consumers_validate_before_publishing(self):
        source = read(CLIENT / "rendering/ImpostorBake.cpp")
        render = block(source, "RenderAtlas(const std::string&")
        self.assertIn("MeshLoader::Read(ImpostorBakeMeshPath(full), true)", render)
        adapter = read(CLIENT / "rendering/rhi/gl/AtlasBake.cpp")
        bake = block(adapter, "BakedAtlas Gl::bake_atlas(")
        self.assertEqual(len(re.findall(r"glGetTextureImage\(\s*out\.albedo", bake)), 1)
        self.assertEqual(len(re.findall(r"glGetTextureImage\(\s*out\.albedo", adapter)), 1)
        self.assertNotIn("glGetTextureImage", source)
        self.assertLess(render.index("graphics().bake_atlas("), render.index("MeasureImpostorCoverage("))
        self.assertIn("MeasureImpostorCoverage(out.rgba, atlas, atlas, n)", compact(render))
        self.assertIn("out.ok = out.alpha_coverage.usable();", render)
        refusal = block(render, "if (!out.ok)")
        for required in ("LUMINUMBRA_CORE_ERROR", "TreeImpostorAtlasName()",
                         "out.alpha_coverage.coverage", "out.textures = {};"):
            self.assertIn(required, refusal)
        self.assertIn("DeleteImpostorTextures(albedo, normal);", block(adapter, "~Colors()"))
        self.assertIn("glDeleteTextures(2, textures);", block(adapter, "void DeleteImpostorTextures("))
        for marker in ("ImpostorBakeResult BakeTreeImpostorAtlas(",
                       "ImpostorAtlasTextures BakeTreeImpostorAtlasToTextures("):
            consumer = block(source, marker)
            # Both consumers render through the validating RenderAtlas with the
            # pipeline's own tree materials.
            self.assertIn("RenderAtlas(rootDir, TreeMaterials(rp), grid, rp.canopy())", consumer)
            self.assertIn("if (!ra.ok)", consumer)
            self.assertNotIn("glGetTexImage", consumer)
        materials = block(source, "TreeBakeMaterials TreeMaterials(const RenderPipeline& rp)")
        self.assertIn("rp.static_model_tex(Canopy::Key(i))", materials)
        canopy = block(source, "ImpostorAtlasTextures BakeCanopyAtlas(")
        self.assertIn("RenderAtlas({}, materials, tree.grid, &tree, level)", canopy)
        self.assertLess(canopy.index("if (!atlas.ok)"), canopy.index("out.ok = true;"))
        self.assertNotIn("glGetTexImage", canopy)
        runtime = block(source, "ImpostorAtlasTextures BakeTreeImpostorAtlasToTextures(")
        self.assertLess(runtime.index("out.alpha_coverage = ra.alpha_coverage;"),
                        runtime.index("if (!ra.ok)"))
        export = block(source, "ImpostorBakeResult BakeTreeImpostorAtlas(")
        self.assertLess(export.index("if (!ra.ok)"), export.index("WritePpm("))
        self.assertIn("ra.alpha_coverage.cells[k]", export)

    def test_runtime_impostor_ownership_follows_registry_generations(self):
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        startup = block(pipeline, "bool RenderPipeline::startup(")
        self.assertIn("ia.discard();", block(startup, "for (const auto& tree : m_canopies)"))
        self.assertIn("refresh_tree_atlases(", block(startup, "if (requested)"))
        refresh = block(pipeline, "void RenderPipeline::refresh_tree_atlases(")
        self.assertIn("ia.adopt(", block(refresh, "if (ia.drawable())"))
        self.assertLess(refresh.index("ia.adopt("), refresh.index("m_treeImpostorImages.retire("))
        cleanup = block(pipeline, "void RenderPipeline::cleanup_gpu_resources(")
        self.assertLess(cleanup.index("m_treeImpostorImages.retire(m_render_registry)"),
                        cleanup.index("m_render_registry.reset()"))
        self.assertIn("gbuffer_input.tree_impostor_images = m_treeImpostorImages;", pipeline)
        self.assertIn("Rhi::ImpostorImages tree_impostor_images;",
                      read(CLIENT / "rendering/RenderInputs.h"))
        self.assertNotRegex(pipeline, r"m_treeImpostor(?:Albedo|Normal)\b")

    def test_refusal_reaches_draw_and_mesh_fallback_without_blocking_entry(self):
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        header = read(CLIENT / "rendering/RenderPipeline.h")
        self.assertIn("m_treeImpostorCoverage = ia.alpha_coverage;", pipeline)
        refresh = block(pipeline, "void RenderPipeline::refresh_tree_atlases(")
        self.assertIn("m_treeImpostorsEnabled = !m_treeBakes.empty();", refresh)
        self.assertIn("m_treeImpostorCoverage = first.coverage;", refresh)
        self.assertLess(refresh.index("if (ia.drawable())"), refresh.index("m_treeBakes = "))
        enabled = block(header, "bool tree_impostor_enabled() const")
        self.assertIn("m_treeImpostorsEnabled && m_treeImpostorCoverage.usable()", enabled)
        self.assertIn("gbuffer_input.tree_impostor_enabled = tree_impostor_enabled();", pipeline)
        gate = block(read(CLIENT / "main_client.cpp"), "auto game_content_error =")
        self.assertIn("!renderPipeline.tree_impostor_coverage().refused()", gate)
        draw = compact(read(CLIENT / "rendering/passes/GBufferPass.cpp"))
        self.assertIn("const bool impostorsOn = input.tree_impostor_enabled;", draw)
        self.assertIn("if (impostorsOn && authoredTree && lod == 3 && cp.impostorTree)", draw)
        self.assertIn("if (cp.impostorTree && !authoredTree) { lod = std::min(lod, 2); }", draw)
        # The measured and fallback paths must both exclude the impostor
        # when its atlas was refused.
        self.assertIn("const auto choice = prop_level(cp, dist, impostorsOn, ctx.lod_view);", draw)
        self.assertIn("int lod = choice.level;", draw)
        level = compact(block(read(CLIENT / "rendering/passes/GBufferPass.cpp"),
                              "LodChoice GBufferPass::prop_level("))
        self.assertIn("const auto& tree = *prop.canopy;", level)
        self.assertIn("const auto levels = atlas ? tree.deviation.size() : tree.meshes.size();",
                      level)
        self.assertIn("return SelectMeshLod(view, distance, prop.maxScale, "
                      "std::span(tree.deviation).first(levels), "
                      "tree.select(distance, prop.maxScale, atlas), prop.previousLod);", level)
        self.assertIn("AuthoredTreeLodConfig(atlas)", level)
        canopy = compact(block(read(CLIENT / "rendering/Canopy.h"), "int select("))
        self.assertIn("return atlas ? level : std::min(level, 2);", canopy)
        self.assertIn("if (impostorsOn && !impostorInstances.empty())", draw)
        lod = read(CLIENT / "rendering/TreeLod.h")
        self.assertIn("impostors ? 65.0f : std::numeric_limits<float>::infinity()", lod)
        self.assertIn('TreeImpostorsRequested(Core::ReadEnvironment("LUMIN_TREE_IMPOSTORS"))',
                      compact(pipeline))

    def test_live_capture_serializes_measured_coverage_and_refusal(self):
        live = compact(read(CLIENT / "rendering/CaptureManifestLive.cpp"))
        self.assertIn("const auto& atlas = pipeline.tree_impostor_coverage();", live)
        for key, value in (("atlas", "TreeImpostorAtlasName()"),
                           ("alpha_coverage", "atlas.coverage"),
                           ("alpha_refused", "atlas.refused()"),
                           ("alpha_status", "std::string(atlas.status())"),
                           ("alpha_min_cell", "atlas.min_cell"),
                           ("alpha_max_cell", "atlas.max_cell"),
                           ("alpha_cell_count", "std::uint64_t(atlas.cell_count)")):
            self.assertIn('input.render_settings.emplace("tree_impostor_' + key + '", ' +
                          value + ');', live)
        # The manifest has a fixed 128-setting budget; full cell values stay in bake JSON.
        settings = re.findall(r'\{"[a-z0-9_]+",|render_settings\.emplace\("', live)
        self.assertLessEqual(len(settings), 128)
        manifest = read(CLIENT / "rendering/CaptureManifest.cpp")
        self.assertIn("input.render_settings", manifest)
        cmake = read(ROOT / "test/CMakeLists.txt")
        self.assertRegex(cmake, r"add_executable\(octa_impostor_test\s+rendering/octa_impostor_test.cpp")

    def test_live_capture_reports_menu_preview_preference_with_schema_1_alias(self):
        live = compact(read(CLIENT / "rendering/CaptureManifestLive.cpp"))
        self.assertIn('{"live_menu_preview_preference", values.live_menu_preview}', live)
        self.assertIn('{"live_menu_preview", values.live_menu_preview}', live)
        manifest = read(CLIENT / "rendering/CaptureManifest.cpp")
        self.assertIn('document["schema"] = 1;', manifest)

    def test_readback_restores_transfer_state_and_uses_bounded_dsa(self):
        source = read(CLIENT / "rendering/ImpostorBake.cpp")
        adapter = read(CLIENT / "rendering/rhi/gl/AtlasBake.cpp")
        guard = block(adapter, "struct BakeGlState")
        for name in ("GL_PACK_ALIGNMENT", "GL_PACK_ROW_LENGTH", "GL_PACK_SKIP_ROWS",
                     "GL_PACK_SKIP_PIXELS", "GL_PACK_IMAGE_HEIGHT", "GL_PACK_SKIP_IMAGES",
                     "GL_PACK_SWAP_BYTES", "GL_PACK_LSB_FIRST"):
            self.assertIn(name, guard)
        self.assertIn("glPixelStorei(pack_names[i], pack_values[i]);", guard)
        self.assertIn("glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);", guard)
        self.assertIn("glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(pack_buffer));", guard)
        render = compact(block(source, "RenderAtlas(const std::string&"))
        self.assertLess(render.index("kImpostorMaxAtlasSide / n"), render.index("const int atlas = n * tile"))
        bake = compact(block(adapter, "BakedAtlas Gl::bake_atlas("))
        self.assertLess(bake.index("resolve(command, materials)"), bake.index("const BakeGlState gl_state;"))
        self.assertIn("static_cast<GLsizei>(command.rgba.size()), command.rgba.data()", bake)
        normal = compact(block(block(adapter, "struct Colors final"), "bool read_normal_rgb("))
        self.assertIn("const BakeGlState gl_state;", normal)
        self.assertIn("static_cast<GLsizei>(pixels.size()), pixels.data()", normal)


class ComparisonAtmosphereWiring(unittest.TestCase):
    def test_capture_weather_uses_final_overlay_inputs_for_direct_snow(self):
        # Direct pins retain the previous driven payload so a preview can restore it.
        # Both receipts must follow the overlay and native verdict at observation time.
        for file, prefix in (("CaptureManifestLive.cpp", "pipeline."), ("TerrainCoverageCapture.cpp", "")):
            with self.subTest(file=file):
                source = re.sub(r"\s+", "", read(CLIENT / "rendering" / file))
                arguments = ",".join(prefix + "get_weather_" + name + "()"
                                     for name in ("state", "type", "intensity"))
                self.assertIn(f"constautoweather=ResolveWeatherOverlayState({arguments});", source)
                for key in ("rain_intensity", "fog_density"):
                    self.assertRegex(source, f'"{key}",(?:double[(])?weather[.]{key}')
                if prefix:
                    self.assertIn('"snow_intensity",double(weather.snow_intensity)', source)
                    self.assertIn('"storm_intensity",double(weather.storm_intensity)', source)

    def test_comparison_pins_follow_live_defaults_for_both_scenarios(self):
        main = read(CLIENT / "main_client.cpp")
        hook = main.index("scenario_runner->onPreRenderCapturePins();")
        self.assertLess(main.index("renderPipeline.set_cloud_state("), hook)
        self.assertLess(main.index("renderPipeline.set_weather_state(weather_state);"), hook)
        drive = read(CLIENT / "core/ScenarioRunnerDrive.cpp")
        weather = re.sub(r"\(\s+", "(", compact(block(drive, "bool ScenarioRunnerImpl::driveWeatherVisual()")))
        self.assertIn('PinComparisonAtmosphere(renderPipeline, root_dir / "data/common/particles", '
                      'g_camera->Position, weather_phase);', weather)
        self.assertIn("renderPipeline.set_season_tick(0);", weather)
        self.assertNotIn("SampleAt(", weather)
        capture = read(CLIENT / "core/ScenarioRunnerCapture.cpp")
        pins = block(capture, "void ScenarioRunnerImpl::onPreRenderCapturePins()")
        self.assertIn("(void)driveWeatherVisual();", pins)
        sweep = re.sub(r"\(\s+", "(", compact(block(pins, "scenario_config.timeofday_sweep_smoke()")))
        self.assertIn('PinComparisonAtmosphere(renderPipeline, root_dir / "data/common/particles", '
                      'g_camera->Position, false);', sweep)
        self.assertLess(sweep.index("PinComparisonAtmosphere("), sweep.index("set_season_tick("))

    def test_complete_atmosphere_and_presentation_replace_live_inputs(self):
        source = read(CLIENT / "core/scenarios/WeatherVisual.cpp")
        pin = compact(block(source, "void PinComparisonAtmosphere("))
        for call in ("pipeline.set_weather_state(state.weather);",
                     "pipeline.set_cloud_state(state.clouds);",
                     "pipeline.set_lightning_state({});",
                     "pipeline.set_time_of_day_hold(true);",
                     "presentation_clock().set_capture_tick(kComparisonPresentationTick, "
                     "kComparisonPresentationRate);",
                     "particles->set_precipitation(particle_data_root, camera_position, "
                     "frame_weather.rain_intensity, frame_weather.snow_intensity);",
                     "particles->set_wind(frame_weather.wind_direction * "
                     "frame_weather.wind_strength * 8.0f);"):
            self.assertIn(call, pin)
        builder = compact(block(read(CLIENT / "core/scenarios/ScenarioCommon.h"),
                                "BuildComparisonAtmosphere(bool rain)"))
        for assignment in ("state.weather.driven = true;",
                           "state.weather.rain_intensity = rain ? 1.0f : 0.0f;",
                           "state.weather.fog_density = rain ? 0.1f : 0.0f;",
                           "state.weather.storm_intensity = rain ? 0.4f : 0.0f;",
                           "state.weather.wetness = rain ? 1.0f : 0.0f;",
                           "state.weather.wind_strength = 0.0f;",
                           "state.clouds.enabled = true;",
                           "state.clouds.shadow_enabled = true;",
                           "state.clouds.coverage_amount = rain ? 0.8f : 0.0f;",
                           "state.clouds.shadow_strength = rain ? 0.45f : 0.0f;"):
            self.assertIn(assignment, builder)
        # set_cloud_state preserves old scroll; only the enabled per-frame
        # advance actually resolves it from the fixed presentation clock.
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        advance = block(pipeline, "void RenderPipeline::advance_cloud_phase(")
        self.assertIn("presentation_clock().capture_seconds()", advance)
        self.assertIn("m_cloud_phase = static_cast<float>(*seconds);", advance)
        self.assertIn("m_cloud_state.scroll_offset = -wind_xz * (m_cloud_phase * speed);", advance)
        self.assertIn("m_cloud_state.scroll_offset -= wind_xz * speed * deltaTime;", advance)
        self.assertNotIn("m_cloud_state.scroll_offset = wind_xz * (m_cloud_phase * speed);", advance)

    def test_actual_inputs_are_snapshotted_with_every_comparison_capture(self):
        capture = read(CLIENT / "core/ScenarioRunnerCapture.cpp")
        for function in ("captureWeatherVisual(", "captureTimeOfDaySweep("):
            body = block(capture, "void ScenarioRunnerImpl::" + function)
            assignment = "stats.atmosphere = ResolvedAtmosphereToJson(renderPipeline);"
            self.assertIn(assignment, body)
            self.assertLess(body.index("!readScenarioPixels("), body.index(assignment))
            self.assertLess(body.index(assignment), body.index("writeScenarioPixels("))
        for file, function in (("WeatherVisual.cpp", "WeatherPixelStatsToJson("),
                               ("TimeOfDaySeasonSweep.cpp", "TimeOfDayPixelStatsToJson(")):
            writer = block(read(CLIENT / "core/scenarios" / file), function)
            self.assertIn('{"atmosphere", stats.atmosphere}', writer)
        snapshot = block(read(CLIENT / "core/scenarios/WeatherVisual.cpp"),
                         "ResolvedAtmosphereToJson(")
        for field in ("driven", "rain_intensity", "snow_intensity", "fog_density",
                      "storm_intensity", "wetness", "wind_direction", "wind_strength"):
            self.assertIn("weather." + field, snapshot)
        for field in ("enabled", "shadow_enabled", "coverage_amount", "biome_variation",
                      "plane_height", "shadow_strength", "scroll_offset", "sun_travel_dir"):
            self.assertIn("clouds." + field, snapshot)
        self.assertIn("pipeline.get_time_of_day()", snapshot)
        self.assertIn("pipeline.get_season_tick()", snapshot)
        self.assertIn("presentation_clock().capture_seconds()", snapshot)
        self.assertIn("particles->wind_velocity()", snapshot)


class DeferredDiagnosticLeaseWiring(unittest.TestCase):
    """Evaluate capture admission and guard every skipped deferred producer."""

    def setUp(self):
        self.targets = read(CLIENT / "rendering/rhi/gl/DiagnosticTargets.cpp")
        self.passes = read(CLIENT / "rendering/passes/GBufferPass.cpp")

    def test_completion_requires_all_six_conditions(self):
        import itertools

        body = block(self.targets, "bool GBufferDiagnosticCapture::complete()")
        expression = re.fullmatch(r"\s*return\s+(.*?);\s*", body, re.S).group(1)
        for captured, framebuffer, lease, failed, refused, coverage in itertools.product(
                (False, True), repeat=6):
            with self.subTest(captured=captured, framebuffer=framebuffer, lease=lease,
                              failed=failed, refused=refused, coverage=coverage):
                actual = cpp_expression(expression, **{
                    "state_->captured": captured, "state_->framebuffer": framebuffer,
                    "state_->attachment_lease": lease, "state_->failed": failed,
                    "state_->refused": refused, "state_->table.complete_coverage()": coverage,
                    "true": True, "false": False})
                self.assertEqual(actual, captured and not framebuffer and not lease
                                 and not failed and not refused and coverage)

    def test_partial_snapshot_readiness_requires_valid_detached_storage(self):
        import itertools

        body = block(self.targets, "bool GBufferDiagnosticCapture::snapshot_ready()")
        expression = re.fullmatch(r"\s*return\s+(.*?);\s*", body, re.S).group(1)
        for captured, framebuffer, lease, failed, refused in itertools.product(
                (False, True), repeat=5):
            with self.subTest(captured=captured, framebuffer=framebuffer, lease=lease,
                              failed=failed, refused=refused):
                actual = cpp_expression(expression, **{
                    "state_->captured": captured, "state_->framebuffer": framebuffer,
                    "state_->attachment_lease": lease, "state_->snapshot_failed": failed,
                    "state_->refused": refused})
                self.assertEqual(actual, captured and not framebuffer and not lease
                                 and not failed and not refused)
        # Unsupported coverage must leave this independent storage diagnostic usable.
        self.assertNotIn("snapshot_failed", block(
            self.targets, "void GBufferDiagnosticCapture::unsupported("))
        for marker in ("void GBufferDiagnosticCapture::abort()",
                       "void GBufferDiagnosticCapture::before_destroy(",
                       "void GBufferDiagnosticCapture::detach_target()"):
            self.assertIn("state_->snapshot_failed = true;", block(self.targets, marker))
        for marker in ("bool GBufferDiagnosticCapture::attach(",
                       "bool GBufferDiagnosticCapture::attach_forward(",
                       "void GBufferDiagnosticCapture::detach()"):
            self.assertIn("abort();", block(self.targets, marker))

    def test_partial_snapshot_display_preserves_strict_publication_identity(self):
        source = read(CLIENT / "rendering/rhi/gl/DebugView.cpp")
        finish = block(block(source, "class DebugView::Frame"), "void finish(")
        self.assertIn("const bool ready = capture_->snapshot_ready();", finish)
        self.assertIn("identity_complete = capture_->complete();", finish)
        self.assertLess(finish.index("snapshot_ready()"), finish.index("capture_.reset()"))
        self.assertIn("return;", block(finish, "if (!ready)"))
        self.assertNotIn("if (!complete)", finish)
        gather = block(source, "void DebugView::finish_frame(")
        self.assertIn('"Identity snapshot (incomplete coverage)"', gather)
        inspect = block(source, "void DebugView::inspect_snapshot(")
        self.assertIn("describe_pixel(", inspect)
        described = block(source, "void DebugView::describe_pixel(")
        self.assertIn('{"identity_complete", m_snapshot->identity_complete}', described)
        self.assertIn("m_snapshot->identity_complete && kind != Pass::ProducerKind::Unsupported", gather)
        readback = block(read(CLIENT / "rendering/DiagnosticReadback.h"),
                         "class DiagnosticFrameCapture")
        self.assertIn("return scope_ ? scope_->complete() : identity_complete_;", readback)
        self.assertIn("identity_complete_ = ending->complete();", readback)
        self.assertIn("frame.identity_complete = identity_complete_;", readback)
        self.assertNotIn("snapshot_ready()", readback)
        bundle = read(CLIENT / "rendering/DiagnosticCapture.cpp")
        self.assertIn("!frame.identity_complete", bundle)
        self.assertIn("!draws.complete_deferred_coverage()", bundle)
        shader = block(read(ROOT / "res/shaders/debug_view.frag"), "vec3 identityColor()")
        self.assertIn("metadata.y == 0u) return unsupportedColor();", shader)
        self.assertIn("if (u_mode == 6) return diagnosticColor(id.x);", shader)

    def test_attachment_wraps_deferred_submission(self):
        execute = block(self.passes, "GBufferDrawStats GBufferPass::execute(")
        attachment = execute.index("GBufferDiagnosticAttachment diagnostic_attachment(")
        self.assertLess(execute.index("ReplayRollback restore_gl("), attachment)
        self.assertLess(execute.index(".begin_gbuffer("), attachment)
        begin = block(read(CLIENT / "rendering/rhi/gl/GBufferDraw.cpp"), "bool Gl::begin_gbuffer(")
        self.assertIn("glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT)", begin)
        for producer in ("geometry_pass_chunks(", "geometry_pass_static_meshes(",
                         "geometry_pass_skinned_meshes("):
            self.assertLess(attachment, execute.index(producer))
        # No extra block can release the attachment before the last producer.
        prefix = execute[:attachment]
        masked = re.sub(r"//[^\n]*|/\*.*?\*/|\"(?:\\.|[^\"\\])*\"",
                        "", prefix, flags=re.S)
        self.assertEqual(masked.count("{"), masked.count("}"))

    def test_unavailable_base_program_invalidates_before_return(self):
        variant = block(self.targets, "Shader* GBufferDiagnosticCapture::variant(")
        unavailable = block(variant, "if (!shader || !shader->IsValid())")
        self.assertLess(unavailable.index('unsupported("diagnostic_base_shader_unavailable",'),
                        unavailable.index("return shader;"))
        for producer in ("geometry_pass_chunks(", "geometry_pass_static_meshes(",
                         "geometry_pass_skinned_meshes("):
            body = block(self.passes, "void GBufferPass::" + producer)
            self.assertLess(body.index("capture->variant("), body.index("ValidDrawProgram("))
        skinned = block(self.passes, "void GBufferPass::geometry_pass_skinned_meshes(")
        self.assertLess(skinned.index("capture->variant("),
                        skinned.index("if (view.begin() == view.end())"))

    def test_queued_impostor_is_invalidated_before_program_refusal(self):
        static = block(self.passes, "void GBufferPass::geometry_pass_static_meshes(")
        queued = block(static, "if (impostorsOn && !impostorInstances.empty())")
        select = queued.index("RefusedImpostorProgram(m_tree_impostor_shader.get(), capture)")
        self.assertLess(select, queued.index("if (!ValidDrawProgram("))
        self.assertIn("return;", block(queued, "if (!ValidDrawProgram("))
        helper = block(self.passes, "Shader* RefusedImpostorProgram(")
        record = helper.index('capture->unsupported("tree_impostor_fragment_output_unavailable", 3)')
        self.assertLess(helper.index("if (!capture)"), record)
        self.assertIn("if (base && base->IsValid())", helper)
        self.assertLess(record, helper.index("return capture->variant(base, false, {}, true)"))
        self.assertIn("ValidDrawProgram(impostor_program, stats)", queued)
        uniforms = queued[queued.index("ValidDrawProgram("):]
        self.assertIn('impostor_program->setMat4("u_proj", static_proj)', uniforms)
        self.assertNotIn("m_tree_impostor_shader->set", uniforms)

    def test_uninstrumented_capture_wraps_original_fragment_and_separates_cache_modes(self):
        shader = block(read(CLIENT / "rendering/Shader.cpp"),
                       "Shader::buildProgram(")
        self.assertIn('"LUMIN_DIAG_ZERO_IDS 1"', shader)
        rename = block(shader, "if (zero_ids && source == &fragmentCode)")
        self.assertIn('defines.emplace_back("main lumin_diagnostic_original_main")', rename)
        wrapper = block(shader, "if (zero_ids)")
        self.assertIn("#undef main", wrapper)
        self.assertIn("layout(location = 6) out uvec4", wrapper)
        self.assertLess(wrapper.index("lumin_diagnostic_original_main();"),
                        wrapper.index("lumin_diagnostic_zero = uvec4(0);"))
        variant = block(self.targets, "Shader* GBufferDiagnosticCapture::variant(")
        self.assertIn("entry.zero_ids == zero_ids", variant)
        self.assertIn('zero_ids ? "LUMIN_DIAG_ZERO_IDS 1" : "LUMIN_DIAG_IDS 1"', variant)
        fixture = read(ROOT / "test/rendering/diagnostic_inspector_test.cpp")
        draw = block(fixture, "void DrawImpostor(")
        for token in ('"tree_impostor.vert"', '"tree_impostor.frag"',
                      "capture.variant(&original, false, {}, true)",
                      "glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, 1)",
                      "glReadPixels(0, 0, 2, 2, GL_RGBA_INTEGER", "DiagnosticId{}"):
            self.assertIn(token, draw)
        self.assertNotIn("glTextureSubImage2D", draw)
        self.assertIn("ASSERT_NO_FATAL_FAILURE(DrawImpostor(*capture, coverage))", fixture)

    def test_unsafe_program_fallbacks_refuse_snapshot_before_return(self):
        variant = block(self.targets, "Shader* GBufferDiagnosticCapture::variant(")
        for marker in ("if (!shader || !shader->IsValid())",
                       "})) {",
                       "if (state_->variants.size() >= kMaxVariants)",
                       "if (!program || (!zero_ids && identity < 0))"):
            failure = block(variant, marker)
            self.assertLess(failure.index("abort();"), failure.index("return shader;"))
        writer = block(self.targets, "void GBufferDiagnosticCapture::write(")
        self.assertIn("abort();", block(writer, "if (entry.zero_ids)"))
        for signature in ("void GBufferDiagnosticCapture::write(",
                          "void GBufferDiagnosticCapture::write_current("):
            body = block(self.targets, signature)
            self.assertRegex(body, r'"diagnostic_writer_without_variant"[^;]*;\s*abort\(\);')

    def test_detached_writers_and_variants_do_no_work(self):
        for signature, work, returned in (
                ("Shader* GBufferDiagnosticCapture::variant(", "if (!shader", "return shader;"),
                ("void GBufferDiagnosticCapture::write(", "for (const auto& entry", "return;")):
            body = block(self.targets, signature)
            guard = "if (!state_->framebuffer)"
            self.assertLess(body.index(guard), body.index(work))
            self.assertIn(returned, block(body, guard))

    def test_unsupported_submission_failure_is_sticky(self):
        writer = block(self.targets, "void GBufferDiagnosticCapture::write(")
        unsupported = block(writer, "if (submission.provenance == DiagnosticProvenance::Unsupported)")
        self.assertIn("state_->failed = true;", unsupported)
        self.assertLess(writer.index("submission.provenance"),
                        writer.index("state_->table.submit(submission, id)"))


class DeferredRasterDiagnosticWiring(unittest.TestCase):
    """Read shipping shader/state paths; GL pixel execution stays in pass_context_test."""

    def setUp(self):
        self.lighting = read(ROOT / "res/shaders/lighting_pass.frag")
        self.fragment = read(ROOT / "res/shaders/g_buffer.frag")
        self.overlay = read(ROOT / "res/shaders/debug_view.frag")
        self.debug = read(CLIENT / "rendering/rhi/gl/DebugView.cpp")
        self.gbuffer = read(CLIENT / "rendering/passes/GBufferPass.cpp")

    def test_shadow_filter_keeps_scalar_taps(self):
        # A shared depth cache or gathers changed compiler contraction even with the
        # same tap order, so the filter keeps one scalar fetch per tap.
        self.assertIn("float filteredShadow(vec3 projected, int cascadeIndex, float bias)",
                      self.lighting)
        self.assertNotIn("ShadowDepths", self.lighting)
        self.assertNotIn("textureGather(", self.lighting)
        selector = block(self.lighting, "float CalculateShadow(")
        self.assertIn("return filteredShadow(projCoords, cascadeIndex, bias);", selector)
        main = block(self.lighting, "void main()")
        for light in ("sun", "moon"):
            self.assertIn(f"CalculateShadow(FragPos, Normal, L_{light}, abs(viewPos.z))", main)

    def test_legacy_sky_skip_requires_replacement_and_preserves_other_consumers(self):
        self.assertNotIn("u_skipLegacySky", self.lighting)
        self.assertNotIn("gl_FragDepth", self.lighting)
        self.assertNotIn("discard", self.lighting)
        header = read(CLIENT / "rendering/passes/LightingPass.h")
        self.assertIn("bool skybox_follows = false", header)
        lighting = read(CLIENT / "rendering/passes/LightingPass.cpp")
        execute = block(lighting, "void LightingPass::execute(")
        self.assertIn("skybox_follows && can_test_depth && !ctx.static_studio", compact(execute))
        self.assertIn("!ctx.far_world_ladder ||", execute)
        self.assertIn("ctx.fullscreen.sampled_depth && PerformanceLevers().Enabled(PerfLever::LadderSkySkip)", compact(execute))
        self.assertIn('setMat4("u_gbufferInverseProjection", ctx.gbuffer_inverse_projection)', execute)
        self.assertIn('{"u_sceneDepth", depth, Image2D, true, 4}', execute)
        self.assertIn("!requested && inputs.depth_source", compact(execute))
        self.assertIn("!m_registry->valid(scene.target)", execute)
        self.assertIn("skip_sky ? inputs.depth_source : Rhi::TargetHandle{}", execute)
        encoder = read(CLIENT / "rendering/rhi/gl/GraphicsDevice.cpp")
        deferred = block(encoder, "void encode(const Draw& draw, const ResolvedDraw& r, Deferred state)")
        early = block(deferred, "if (r.depth_source)")
        self.assertIn("glClearBufferfv(GL_COLOR, 0, zero.data())", early)
        self.assertIn("glBlitNamedFramebuffer(r.depth_source", early)
        self.assertIn("glDepthRange(0.0, 0.0)", early)
        self.assertIn("glDepthFunc(GL_LESS)", early)
        self.assertIn("glDepthMask(GL_FALSE)", early)
        self.assertIn("glEnable(GL_DEPTH_TEST)", early)
        self.assertLess(deferred.index("if (r.depth_source)"), deferred.index("submit(draw,"))
        state = block(encoder, "class LightingDepthState")
        for saved in ("GL_DEPTH_TEST", "GL_DEPTH_FUNC", "GL_DEPTH_WRITEMASK",
                      "GL_DEPTH_RANGE", "GL_DEPTH_CLEAR_VALUE"):
            self.assertIn(saved, state)
        for restored in ("glDepthFunc", "glDepthMask", "glDepthRange", "glClearDepth",
                         "glEnable(GL_DEPTH_TEST)", "glDisable(GL_DEPTH_TEST)"):
            self.assertIn(restored, state)
        gbuffer = block(self.gbuffer, "GBufferDrawStats GBufferPass::execute(")
        self.assertIn(".begin_gbuffer(", gbuffer)
        begin = block(read(CLIENT / "rendering/rhi/gl/GBufferDraw.cpp"), "bool Gl::begin_gbuffer(")
        self.assertLess(begin.index("glClearDepth(0.0)"), begin.index("glClear("))
        self.assertLess(begin.index("glDepthFunc(GL_GREATER)"), begin.index("glClear("))
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        stage = block(pipeline, "void RenderPipeline::execute_stage_lighting(")
        self.assertIn("m_lighting_pass->execute(m_frame_lighting_ctx, caller, sky_replaces_color);", stage)
        depth_copy = block(pipeline, "void RenderPipeline::execute_stage_depth_blit_to_lighting(")
        self.assertIn("graphics().copy_depth(", depth_copy)
        self.assertIn("m_lighting_pass->depth_copied_from_gbuffer()", depth_copy)
        copied = block(encoder, "bool copy_depth(")
        self.assertRegex(copied, r"if \(!already_copied\)\s+glBlitFramebuffer\(")
        self.assertIn("m_depth_copied_from_gbuffer = false", execute)
        self.assertLess(execute.index("graphics().draw_fullscreen("),
                        execute.index("m_depth_copied_from_gbuffer = skip_sky"))
        skybox = block(pipeline, "void RenderPipeline::execute_stage_skybox(")
        predicate = re.search(r"sky_replaces_color = ([^;]+);", stage).group(1)
        sky_predicate = re.search(r"if \((.*?)\) \{", skybox, re.S).group(1)
        self.assertEqual("".join(predicate.split()), "".join(sky_predicate.split()))
        replacement = block(skybox, "if (m_cloud_quality > 0")
        self.assertIn("SkyboxPass::composite(", replacement)
        composite = block(encoder, "void encode(const Draw& draw, const ResolvedDraw& r, Composite)")
        self.assertLess(composite.index("glDisable(GL_BLEND)"), composite.index("submit(draw,"))
        schedule = pipeline[pipeline.index("kTable = {"):]
        for consumer in ("opaque_snapshot", "god_rays", "aerial", "taau_resolve", "debug_view"):
            self.assertLess(schedule.index('{"skybox"'), schedule.index('{"' + consumer + '"'))
        composite = read(ROOT / "res/shaders/cloud_composite.frag")
        self.assertIn("if (d > 0.0)", composite)
        # The reduced dome is display-encoded; the composite writes its radiance.
        self.assertIn("vec3 display = texture(u_cloudColor, TexCoords).rgb;", composite)
        self.assertIn("FragColor = vec4(radianceForDisplay(display) / max(u_displayExposure, 1e-4)"
                      ", 1.0);", composite)

    def test_cascade_observation_matches_actual_selector_at_every_split(self):
        selector = block(self.lighting, "float CalculateShadow(")
        tint = block(self.lighting, "vec3 SampleShadowTint(")
        increments = re.findall(r"cascadeIndex \+= \((viewDepth > u_cascadeSplits\.[xyz])\) \? 1: 0;", selector)
        self.assertEqual(increments, re.findall(
            r"cascadeIndex \+= \((viewDepth > u_cascadeSplits\.[xyz])\) \? 1: 0;", tint))
        self.assertEqual(len(increments), 3)
        self.assertIn("u_lightSpaceMatrices[cascadeIndex] * vec4(fragPos, 1.0)", selector)
        observation = re.search(r"diagnosticCascade = vec3\(float\((.*?)\), projCoords.xy\);", selector)
        self.assertIsNotNone(observation)
        for depth, expected in ((0, 0), (1, 0), (1.0001, 1), (2, 1),
                                (2.0001, 2), (3, 2), (3.0001, 3), (8, 3)):
            with self.subTest(depth=depth):
                selected = sum(cpp_expression(expression, **{
                    "viewDepth": depth, "u_cascadeSplits.x": 1,
                    "u_cascadeSplits.y": 2, "u_cascadeSplits.z": 3})
                               for expression in increments)
                self.assertEqual(selected, expected)
                self.assertEqual(cpp_expression(observation.group(1), cascadeIndex=selected), selected)
        self.assertLess(selector.index("diagnosticCascade = vec3(float("), selector.index("// 3. PCF"))

    def test_shadow_uv_and_footprint_come_from_the_production_projection(self):
        selector = block(self.lighting, "float CalculateShadow(")
        for statement in ("diagnosticCascade = vec3(float(cascadeIndex), projCoords.xy);",
                          "vec2 shadowSize = vec2(textureSize(u_shadowCascades, 0).xy);",
                          "u_lightSpaceMatrices[cascadeIndex] * vec4(fragPos + diagnosticDpdx, 1.0)",
                          "u_lightSpaceMatrices[cascadeIndex] * vec4(fragPos + diagnosticDpdy, 1.0)",
                          "vec2 uvDx = (lightDx.xy / lightDx.w) * 0.5 + 0.5 - projCoords.xy;",
                          "vec2 uvDy = (lightDy.xy / lightDy.w) * 0.5 + 0.5 - projCoords.xy;",
                          "max(length(uvDx * shadowSize), length(uvDy * shadowSize))",
                          "diagnosticShadowUv = vec3(projCoords.xy, log2(max(footprint, 1e-8)));",
                          "diagnosticCascade = vec3(insideAny ? -1.0 : -3.0);"):
            self.assertIn(statement, selector)
        self.assertIn("candidate < 4", selector)
        self.assertIn("light.w != 0.0 && projected.z >= 0.0 && projected.z <= 1.0", selector)
        self.assertIn("all(greaterThanEqual(projCoords, vec3(0.0)))", selector)
        self.assertIn("vec3 diagnosticCascade = vec3(-2.0);", self.lighting)
        self.assertIn("u_contributionMode == 34) diagnosticValue = diagnosticCascade", self.lighting)
        self.assertIn("u_contributionMode == 35) diagnosticValue = diagnosticShadowUv", self.lighting)
        for sentinel in (-1, -2, -3):
            self.assertIn(f"all(equal(contribution.rgb, vec3({sentinel}.0)))", self.overlay)

    def test_shadow_footprint_derivatives_precede_all_main_branches_and_keep_sun_observation(self):
        main = block(self.lighting, "void main()")
        prefix = main[:main.index("// Alpha zero")]
        self.assertNotRegex(re.sub(r"//[^\n]*", "", prefix),
                            r"\b(?:if|for|while|return|discard)\b|\?")
        for axis in ("x", "y"):
            derivative = f"diagnosticDpd{axis} = dFd{axis}(FragPos);"
            self.assertEqual(self.lighting.count(f"dFd{axis}(FragPos)"), 1)
            self.assertIn(derivative, prefix)
            self.assertNotIn(f"dFd{axis}(", block(self.lighting, "float CalculateShadow("))
        self.assertIn("bool diagnosticValid = diagnosticPositionAt(TexCoords, diagnosticViewPos);", prefix)
        self.assertIn("vec3 FragPos = vec3(u_inverseView * vec4(diagnosticViewPos, 1.0));", prefix)
        globals = self.lighting[:self.lighting.index("float CalculateShadow(")]
        for declaration in ("vec3 diagnosticDpdx;", "vec3 diagnosticDpdy;",
                            "bool diagnosticShadowObserved = false;"):
            self.assertIn(declaration, globals)
        selector = block(self.lighting, "float CalculateShadow(")
        observation = block(selector, "if (!diagnosticShadowObserved)")
        self.assertIn("diagnosticShadowObserved = true;", observation)
        self.assertIn("diagnosticCascade = vec3(float(cascadeIndex), projCoords.xy);", observation)
        self.assertIn("diagnosticShadowUv = vec3(projCoords.xy, log2(max(footprint, 1e-8)));", observation)
        self.assertLess(main.index("CalculateShadow(FragPos, Normal, L_sun"),
                        main.index("CalculateShadow(FragPos, Normal, L_moon"))

    def test_shadow_footprint_rejects_every_incomplete_quad_with_the_existing_sentinel(self):
        validity = block(self.lighting, "bool diagnosticPositionAt(")
        bounds = block(self.lighting, "bool diagnosticUvInsideTarget(")
        self.assertIn("all(greaterThanEqual(uv, vec2(0.0))) && "
                      "all(lessThanEqual(uv, vec2(1.0)))", bounds)
        self.assertIn("diagnosticUvInsideTarget(uv) && reconstructed", validity)
        for statement in ("farWorldPosition(gPosition, u_sceneDepth, uv, position)",
                          "reconstructed && !any(isnan(position)) &&",
                          "dot(position, position) >= 1e-8"):
            self.assertIn(statement, validity)
        main = block(self.lighting, "void main()")
        prefix = main[:main.index("// Alpha zero")]
        for statement in (
                "float diagnosticNeighbourOffset = 1.0 - 2.0 * mod(floor(gl_FragCoord.y), 2.0);",
                "vec2 diagnosticNeighbourUv = TexCoords + dFdyFine(TexCoords) * diagnosticNeighbourOffset;",
                "bool diagnosticNeighbourValid = diagnosticPositionAt(diagnosticNeighbourUv, diagnosticNeighbourPos);",
                "float diagnosticColumnValid = float(diagnosticValid && diagnosticNeighbourValid);",
                "float diagnosticValidityDx = dFdxFine(diagnosticColumnValid);"):
            self.assertIn(statement, prefix)
        predicate = re.search(r"diagnosticQuadValid = ([^;]+);", prefix).group(1)
        # Fine horizontal differences of paired columns include the diagonal,
        # without undefined higher-order derivatives or divergent derivative calls.
        for mask in range(16):
            columns = [float(bool(mask & (1 << x)) and bool(mask & (1 << (x + 2))))
                       for x in range(2)]
            for lane in range(4):
                with self.subTest(mask=mask, lane=lane):
                    self.assertEqual(cpp_expression(
                        predicate, diagnosticColumnValid=columns[lane % 2],
                        diagnosticValidityDx=columns[1] - columns[0]), mask == 15)
        selector = block(self.lighting, "float CalculateShadow(")
        supported = block(selector, "if (diagnosticQuadValid)")
        self.assertIn("float footprint =", supported)
        self.assertIn("diagnosticShadowUv = vec3(projCoords.xy, log2(max(footprint, 1e-8)));",
                      supported)
        self.assertIn("vec3 diagnosticShadowUv = vec3(-2.0);", self.lighting)
        self.assertIn("if (diagnosticQuadValid) diagnosticShadowUv = diagnosticCascade;", selector)
        self.assertIn("all(equal(contribution.rgb, vec3(-2.0)))) value = unsupportedColor();",
                      self.overlay)

    def test_wireframe_depth_policy_and_full_restoration_are_wired(self):
        attach = block(self.debug, "void attach(")
        detach = block(self.debug, "void detach()")
        self.assertIn("glPolygonMode(GL_FRONT_AND_BACK, view == Overdraw ? GL_FILL : GL_LINE);", attach)
        self.assertIn("DebugView::replay_depth_policy();", attach)
        self.assertIn("glDepthMask(GL_FALSE);", block(self.debug, "void DebugView::replay_depth_policy()"))
        self.assertLess(attach.index("std::make_unique<ReplayStateGuard>"),
                        attach.index("glPolygonMode("))
        self.assertIn('entry.shader->setInt("u_surfaceMode", view == Wireframe ? RawFinite : view);',
                      self.debug)
        self.assertIn('gDiagnosticSurface = vec4(diagnosticValue, diagnosticRasterDepth);',
                      self.fragment)
        self.assertIn("replay_guard.reset();", detach)
        self.assertLess(detach.index("glFramebufferTexture2D("), detach.index("replay_guard.reset();"))
        policy = block(self.debug, "void DebugView::replay_depth_policy()")
        self.assertIn("glDepthFunc(GL_GEQUAL);", policy)
        self.assertIn("glDepthMask(GL_FALSE);", policy)
        chunks = block(self.gbuffer, "void GBufferPass::geometry_pass_chunks(")
        self.assertLess(chunks.index("uniforms.Prepare(command)"),
                        chunks.index("DebugViewPass::replay_depth_policy();"))
        self.assertIn("replay.a >= texelFetch(gDepth, pixel, 0).r", self.overlay)
        execute = block(self.debug, "void DebugView::execute(")
        self.assertIn("overlay_guard = std::make_unique<ReplayStateGuard>", execute)
        self.assertIn("GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE", execute)
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        dispatch = block(pipeline, "void RenderPipeline::dispatch_stages(")
        self.assertIn("DebugViewPass::controls().wireframe = m_frame_prepared.wireframe;", dispatch)
        self.assertNotIn("GL_LINE", dispatch)
        # Every live geometry frame invalidates its previous plane, even when an
        # identity owner or a replay refusal prevents the current frame from drawing.
        self.assertIn("DebugViewPass::geometry_requested() ||", dispatch)
        self.assertLess(dispatch.index("DebugViewPass::geometry_requested() ||"),
                        dispatch.index("m_debug_view_pass->begin_frame("))
        mdi = block(pipeline, "void RenderPipeline::draw_chunks_mdi(")
        adapter = block(read(CLIENT / "rendering/rhi/gl/TerrainPool.cpp"),
                        "void TerrainStream::submit(")
        self.assertIn(".replay = diagnostic_replay || m_gpu_timers_suppressed", mdi)
        self.assertIn(".frozen = m_far_world_paired", mdi)
        self.assertLess(adapter.index("PreserveReplayObject(ReplayObjectKind::VertexArray, arrays[b])"),
                        adapter.index("glBindVertexBuffer(1, frame.origin_buffer"))
        self.assertIn("ReplayRollback restore_cursor", mdi)
        self.assertIn("m_mdi_stream.restore_cursor(saved_cursor);", block(mdi, "if (diagnostic_replay)"))

    def test_overdraw_shader_pins_match_shipping_sources(self):
        import hashlib

        manifest = json.loads(read(ROOT / "test/rendering/shader_scenes/scenes.json"))
        for name, inventory in (("g_buffer.frag", "inputs"),
                                ("debug_view.frag", "diagnostic_shader_sha256")):
            path = "res/shaders/" + name
            payload = (ROOT / path).read_bytes().replace(b"\r\n", b"\n")
            self.assertEqual(manifest[inventory][path], hashlib.sha256(payload).hexdigest())

    def test_overdraw_adds_one_per_surviving_fragment_with_depth_off(self):
        attach = block(self.debug, "void attach(")
        additive = block(attach, "if (view == Overdraw)")
        for statement in ("glEnablei(GL_BLEND, 6);",
                          "glBlendFuncSeparatei(6, GL_ONE, GL_ONE, GL_ONE, GL_ONE);",
                          "glBlendEquationSeparatei(6, GL_FUNC_ADD, GL_FUNC_ADD);"):
            self.assertIn(statement, additive)
        policy = block(self.debug, "void DebugView::replay_depth_policy()")
        self.assertIn("glDisable(GL_DEPTH_TEST);", block(policy,
                      "if (controls().surface_owner->m_surface->view == Overdraw)"))
        self.assertIn("glDepthMask(GL_FALSE);", policy)
        self.assertIn("outputs.fill(GL_NONE)", attach)
        self.assertIn("if (u_surfaceMode == 37) gDiagnosticSurface = vec4(1.0, 0.0, 0.0, 0.0);",
                      self.fragment)
        self.assertGreater(self.fragment.index("if (u_surfaceMode == 37)"),
                           self.fragment.rindex("discard;"))
        header = read(CLIENT / "rendering/passes/DebugViewPass.h")
        self.assertIn("Overdraw = 37", header)
        self.assertIn('"overdraw"', header)
        self.assertIn("return view == Wireframe || view == Overdraw;", header)
        self.assertIn("control.view == Overdraw ? None", header)
        # A selected Overdraw view outranks the global wireframe toggle in both resolvers.
        self.assertIn("return controls().enabled && controls().view == Overdraw;", header)
        self.assertIn("return overdraw_selected() ? Overdraw : controls().wireframe ? Wireframe"
                      " : controls().view;", header)
        self.assertIn("if (control.wireframe && !overdraw_selected())", header)

    def test_overdraw_ramp_reserves_saturation_and_does_not_read_final_colour(self):
        count = block(self.overlay, "if (u_mode == 37)")
        self.assertIn("count >= 16.0 ? vec3(0.0, 1.0, 1.0)", count)
        self.assertIn("count < 1.0 ? vec3(0.0)", count)
        self.assertIn("(count - 1.0) / 14.0", count)
        self.assertIn("(16.0 - count) / 15.0", count)
        self.assertIn("texelFetch(gContribution, pixel, 0).r", count)
        for source in ("gAlbedo", "gDepth", "gPosition", "gNormalMaterial"):
            self.assertNotIn(source, count)
        legend = block(read(CLIENT / "rendering/passes/DebugViewPass.cpp"),
                       "std::string_view DebugViewPass::contribution_legend(")
        for label in ("depth test OFF", ">=16=cyan saturation", "authored/impostor/forward/sky unavailable"):
            self.assertIn(label, legend)

    def test_overdraw_inspection_reads_one_live_top_left_pixel_and_refuses_stale_values(self):
        count = block(self.overlay, "if (u_mode == 37)")
        execute = block(self.debug, "void DebugView::execute(")
        begin = block(self.debug, "DebugView::begin_frame(")
        geometry = block(begin, "if (Pass::geometry_requested())")
        self.assertIn("return {};", geometry)
        self.assertNotIn("inspect_requested", geometry)
        self.assertLess(begin.index("if (Pass::geometry_requested())"),
                        begin.index("std::exchange(control.inspect_requested, false)"))
        self.assertIn("!ctx.frozen_replay && view == Overdraw && "
                      "std::exchange(controls().inspect_requested, false)", compact(execute))
        self.assertNotIn("inspector_open", execute)
        self.assertIn("all(equal(ivec2(gl_FragCoord.xy), ivec2(0)))", count)
        self.assertIn("texelFetch(gContribution, ivec2(u_pixelX, u_pixelY), 0).r", count)
        self.assertIn("inspectorNormalDepth = vec4(selected, 0.0, 0.0, float(u_contributionReady));", count)
        self.assertIn("static_cast<int>(ctx.internal_h()) - 1 - controls().y", execute)
        self.assertIn("contribution_extent(ctx.internal_w(), ctx.internal_h())", execute)
        self.assertIn("glNamedBufferSubData(m_snapshot->sample_buffer, 0, sizeof(empty), &empty);", execute)
        self.assertIn("Gl::read_inspector_pixel(m_snapshot->sample_buffer, pixel)", execute)
        self.assertIn("pixel.normal_depth[3] == 1.0f", execute)
        self.assertIn("Overdraw count >=16 (saturated); depth test OFF", execute)
        self.assertIn("Overdraw count unavailable (producer, target or selected pixel)", execute)
        self.assertIn('if (view != Overdraw || !controls().result.starts_with("Overdraw count "))', execute)
        self.assertIn("controls().result.clear();", block(execute, "if (view != Overdraw"))
        self.assertLess(execute.index("glNamedBufferSubData("), execute.index("AttributedGl::Submit("))
        self.assertLess(execute.index("AttributedGl::Submit("), execute.index("Gl::read_inspector_pixel("))
        readback = block(self.debug, "bool Gl::read_inspector_pixel(")
        self.assertIn("GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT", readback)
        self.assertLess(readback.index("glMemoryBarrier("), readback.index("glGetBufferSubData("))

    def test_replay_refusal_matrix_precedes_every_allocation_and_gl_call(self):
        import itertools

        scope = block(self.debug, "DebugView::SurfaceFrame::SurfaceFrame(")
        guard = re.search(r"if \((.*?)\) \{\s*return;", scope, re.S)
        self.assertIsNotNone(guard)
        for requested, selected_replay, replay, frozen, capture, owner in itertools.product(
                (False, True), repeat=6):
            actual = cpp_expression(guard.group(1), **{
                "Pass::geometry_requested()": requested,
                "Pass::replay_mode(Pass::geometry_view())": selected_replay, "replay": replay,
                "ctx.frozen_replay": frozen, "GBufferDiagnosticCapture::Current()": capture,
                "control.surface_owner": owner})
            self.assertEqual(actual, not requested or selected_replay != replay
                             or frozen or capture or not owner)
        self.assertLess(guard.end(), scope.index("std::make_unique<SurfaceState>"))
        self.assertLess(guard.end(), scope.index("->attach(ctx, gbuffer)"))
        gbuffer = block(self.gbuffer, "GBufferDrawStats GBufferPass::execute(")
        replay = block(gbuffer, "if (DebugViewPass::geometry_requested()")
        self.assertNotIn("glClear(", replay)
        self.assertIn("if (replay.ready())", replay)
        self.assertIn("ReplayRollback restore_timing", replay)
        self.assertIn("m_last_static_prop_cpu_ms = production_static_cpu_ms;", replay)
        for producer in ("geometry_pass_chunks(", "geometry_pass_static_meshes(", "geometry_pass_skinned_meshes("):
            self.assertEqual(replay.count(producer), 1)

    def test_snapshot_lifecycle_keeps_current_context_and_single_lease_check(self):
        begin = block(self.debug, "DebugView::begin_frame(")
        finish = block(self.debug, "void DebugView::end_frame(")
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        dispatch = block(pipeline, "void RenderPipeline::dispatch_stages(")
        self.assertIn("auto diagnostic_frame =", dispatch)
        self.assertNotIn("const auto diagnostic_frame", dispatch)
        self.assertIn("return std::make_shared<Frame>(*this);", begin)
        self.assertNotIn("std::make_shared<Frame>(*this, ctx)", begin)
        self.assertEqual(begin.count("m_snapshot->targets.reset()"), 1)
        self.assertLess(begin.index("if (!m_snapshot->targets.reset() ||"),
                        begin.index("m_snapshot->draws.clear();"))
        self.assertIn("Identity attachment still leased", begin)
        self.assertLess(finish.index("frame->finish(ctx);"), finish.index("frame.reset();"))
        self.assertLess(dispatch.index("(this->*fn)(camera);"),
                        dispatch.index("DebugViewPass::end_frame("))
        chunks = block(self.gbuffer, "void GBufferPass::geometry_pass_chunks(")
        self.assertEqual(chunks.count("uniforms.Prepare(command)"), 1)
        self.assertLess(chunks.index("if (!uniforms.Prepare(command))"),
                        chunks.index("diagnostic_draw.prepare(command);"))
        self.assertNotIn('capture->unsupported("authored_static_surface")', self.gbuffer)

    def test_fresh_live_overlays_prepare_and_restore_bounded_inspector_storage(self):
        execute = block(self.debug, "void DebugView::execute(")
        prepare = block(self.debug, "bool DebugView::prepare_inspector_storage()")
        self.assertIn("if (contribution_view && !prepare_inspector_storage())", execute)
        refusal = block(execute, "if (contribution_view && !prepare_inspector_storage())")
        self.assertEqual(compact(refusal), "return;")
        self.assertLess(execute.index("if (contribution_view && !prepare_inspector_storage())"),
                        execute.index("identity_view && (!m_snapshot"))
        self.assertLess(execute.index("if (!shader || !shader->IsValid() || m_vao == 0)"),
                        execute.index("if (contribution_view && !prepare_inspector_storage())"))
        predicate = re.search(r"const bool identity_view =\s*(.*?);", execute, re.S).group(1)
        for enabled in (False, True):
            for wireframe in (False, True):
                for mode in (0, 5, 6, 12, 30, 34, 36, 37):
                    for contribution in (False, True):
                        self.assertEqual(cpp_expression(predicate, **{
                            "controls().enabled": enabled, "controls().wireframe": wireframe,
                            "view": mode, "DrawId": 6, "contribution_view": contribution}),
                            (enabled or wireframe) and mode >= 6 and not contribution)
        self.assertIn("InspectorStorageBinding bindings;", prepare)
        self.assertIn("if (m_snapshot->sample_buffer == 0)", prepare)
        self.assertIn("sizeof(InspectorPixel), &empty, GL_STREAM_READ", compact(prepare))
        guard = re.search(r"if \((sample_bytes != sizeof\(InspectorPixel\))\)", prepare)
        self.assertIsNotNone(guard)
        for size in (-1, 0, 47, 48, 49, 96):
            self.assertEqual(cpp_expression(guard.group(1), **{
                "sample_bytes": size, "sizeof(InspectorPixel)": 48}), size != 48)
        invalid = block(prepare, "if (sample_bytes != sizeof(InspectorPixel))")
        self.assertIn("m_snapshot->reset_sample();", invalid)
        self.assertIn("return false;", invalid)
        self.assertLess(execute.index("storage_binding.emplace();"),
                        execute.index("glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7,"))
        self.assertLess(execute.index("glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7,"),
                        execute.index("AttributedGl::Submit("))

    def test_per_frame_mode_update_retains_storage_for_the_wireframe_toggle(self):
        host = read(CLIENT / "rendering/passes/DebugViewPass.cpp")
        self.assertIn("m_view.release_if_disabled();", block(host, "void DebugViewPass::set_mode("))
        setter = block(self.debug, "void DebugView::release_if_disabled(")
        guard = re.search(r"if \((.*?)\) \{", setter).group(1)
        for snapshot in (False, True):
            for enabled in (False, True):
                for wireframe in (False, True):
                    self.assertEqual(cpp_expression(guard, **{
                        "m_snapshot": snapshot, "controls().enabled": enabled,
                        "controls().wireframe": wireframe}),
                        snapshot and not enabled and not wireframe)
        self.assertIn("m_snapshot.reset();", setter)
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        self.assertIn("m_debug_view_pass->set_mode(mode);",
                      block(pipeline, "void RenderPipeline::set_debug_view("))
        client = read(CLIENT / "main_client.cpp")
        self.assertIn("renderPipeline.set_debug_view(", client)

    def test_linear_scene_reaches_one_mandatory_display_transform(self):
        for name in ("lighting_pass", "foliage", "skybox", "volumetric_lighting",
                     "water", "glass_oit", "taau_resolve"):
            with self.subTest(shader=name):
                source = read(ROOT / "res/shaders" / (name + ".frag"))
                if name == "skybox":
                    # The dome authors its colour on the fitted curve, then writes
                    # the radiance post.frag maps back to it. It never presents.
                    self.assertNotIn("u_exposure", source)
                    self.assertIn("FragColor = vec4(radianceForDisplay(skyColor)", source)
                    continue
                self.assertNotRegex(source, r"u_exposure|2\.51\s*\*|1\.0\s*/\s*2\.2")
        post = read(ROOT / "res/shaders/post.frag")
        grade = block(post, "vec3 gradeForDisplay(vec3 color) {")
        order = ["float gradeLuma", "color *= u_lightWarmth", "color = pow(color",
                 "color = max(color, vec3(4.0 / 255.0))"]
        offsets = [grade.index(term) for term in order]
        self.assertEqual(offsets, sorted(offsets))
        main = block(post, "void main()")
        # Only uncovered dome at cleared depth bypasses the grade.
        order = ["color *= u_exposure", "2.51 * color", "texelFetch(u_sceneDepth",
                 "if (skyDome) {", "color = gradeForDisplay(color);", "texture(u_lookLut"]
        offsets = [main.index(term) for term in order]
        self.assertEqual(offsets, sorted(offsets))
        self.assertIn(".r == 0.0;", main)
        self.assertIn("skyDome = clearedDepth && texelFetch(u_scene, depthTexel, 0).a == 1.0;",
                      main)
        host = read(CLIENT / "rendering/passes/PostPass.h")
        self.assertNotIn("FinalBlitPass{}", host)
        self.assertIn('"u_bloomStage"', host)
        self.assertIn('{"u_sceneDepth", inputs.sampled_depth, Rhi::ViewDimension::Image2D, true}',
                      host)
        self.assertIn('{"u_skyDomeUngraded", !ctx.static_studio && '
                      'registry.valid(inputs.sampled_depth) ? 1 : 0}', " ".join(host.split()))
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        final = block(pipeline, "void RenderPipeline::execute_stage_final_blit(")
        self.assertIn("ctx.exposure = m_frame_lighting_ctx.exposure;", final)
        self.assertIn("m_bloom_quality", final)
        preview = read(CLIENT / "rendering/static_preview/StaticRenderer.cpp")
        self.assertLess(preview.index("impl.post.execute("), preview.index("impl.host.read_frame("))
        adapter = read(CLIENT / "rendering/rhi/gl/StaticPreview.cpp")
        capture = block(adapter, "void StaticPreview::read_frame(")
        self.assertLess(capture.index("glReadBuffer(GL_COLOR_ATTACHMENT0)"),
                        capture.index("glReadPixels("))

    def test_display_probes_run_the_production_post_shader(self):
        directory = ROOT / "test/rendering"
        probes = {
            "FarWorldFogGl_test.cpp": (
                "ProductionMistUsesSkyLightAndNightExtinctionIsNeutral",
                "ProductionMoonlitGroundIsDimAndKeepsMaterialChroma",
                "GrassDoesNotBrightenOrFlashGreenWhenTheSunSets",
            ),
            "render_smoke_test.cpp": (
                "class SkyDomeProbe", "struct ControlledSkyCapture",
                "EmissiveCalibrationMonotonic", "RoughAmbientReflectionMatchesIntegratedGgx",
                "ReversedDepthCloudMaskPreservesDistantGeometry",
            ),
            "render_capture_test.cpp": (
                "ExposureScalesLuminanceMonotonicOnGpu", "TwilightVeilPreservesGroundRatio",
                "BlackSurfacesKeepTheDisplayFloorWhileClearedSkyStaysBlack",
                "MoonlitSurfaceHasNavigableLumaAndMoonlessFloor",
                "MoonlitDarkSoilStaysReadableThroughAstronomicalTwilight",
            ),
        }
        # Inspect raw GLSL strings too. Renaming a replica must not evade the guard.
        replica = (r"\b(?:NeutralDisplay(?:Level)?|GradedDisplay|CinematicGrade|probeDisplay|"
                   r"kExposureFrag|DisplayGreySurfaceLuma|curvedToe|gradeLuma)\b|"
                   r"\b2\.(?:51|43)f?\b|\b1(?:\.0?)?f?\s*/\s*2\.2f?\b|3\.5f?\s*/\s*255|"
                   r"\b1\.30f\s*,\s*1\.42f")
        for name, sites in probes.items():
            source = read(directory / name)
            with self.subTest(file=name):
                self.assertIsNone(re.search(replica, source))
                self.assertIn('#include "DisplayProbe.h"', source)
                self.assertIn("PostPass::cinematic_defaults()", source)
                for site in sites:
                    with self.subTest(site=site):
                        body = mask_cpp(block(source, site))
                        self.assertIn("DisplayProbe", body)
                        self.assertRegex(body, r"\.(pixel|present|bytes)\(|PresentedLuma\(display,")
        capture = read(directory / "render_capture_test.cpp")
        self.assertIn("display.pixel(", block(capture, "float PresentedLuma("))
        helper = read(directory / "DisplayProbe.h")
        self.assertNotRegex(helper, replica)
        init = block(helper, "explicit DisplayProbe(")
        self.assertIn("program_ = ProbeShaders::LinkProgram(", init)
        self.assertIn('"res/shaders/post.frag"', init)
        draw = block(helper, "void draw(")
        for token in ("glUseProgram(program_)", "setGrade(program_, grade)",
                      "glDrawArrays(GL_TRIANGLES, 0, 3)", "glReadPixels("):
            self.assertIn(token, draw)
        for uniform in ("u_scene", "u_lookLut", "u_sceneDepth", "u_skyDomeUngraded",
                        "u_exposure", "u_saturation", "u_contrast", "u_lightWarmth",
                        "u_shadowTint", "u_highlightTint", "u_splitToneStrength"):
            self.assertIn(f'"{uniform}"', helper)

    def test_lighting_requests_reach_the_passes_that_draw_them(self):
        self.assertEqual(self.lighting.count("ambient *= u_ambientLook;"), 1)
        rendering = CLIENT / "rendering"
        lighting = compact(read(rendering / "passes/LightingPass.cpp"))
        self.assertIn("ctx.static_studio ? RuntimeLighting::kUnit : ctx.lighting.ambient", lighting)
        post = compact(read(rendering / "passes/PostPass.h"))
        self.assertIn('{"u_bloomGain", bloom ? look.bloom_intensity : 0.f}', post)
        self.assertIn('{"u_exposure", presented_exposure(ctx) * look.exposure_scale}', post)
        # Sky and haze divide this out, so the bias would cancel if it were here.
        self.assertNotIn("exposure_scale", block(
            read(rendering / "passes/PostPass.h"), "static float presented_exposure("))
        pipeline = read(rendering / "RenderPipeline.cpp")
        flat = compact(pipeline)
        self.assertIn("refresh_runtime_lighting();", block(pipeline, "void RenderPipeline::prepare_frame("))
        self.assertIn("ctx.lighting = m_runtime_lighting;", flat)
        self.assertIn("ctx.lighting = m_frame_lighting_ctx.lighting;", flat)
        self.assertIn("atmo.inscatter_strength * m_runtime_lighting.scatter_scale", flat)
        for reader in ("ctx.volumetric_quality = drawn_volumetric_quality(); ctx.sun",
                       "facts.froxels_enabled = drawn_volumetric_quality() > 0",
                       "set_froxel_input(drawn_volumetric_quality(),"):
            self.assertIn(reader, flat)
        gather = compact(block(pipeline, "std::size_t RenderPipeline::gather_lights("))
        append = gather.index("AppendSubmittedLights(m_light_submissions->accepted()")
        self.assertLess(append, gather.index("m_light_submissions->reset_frame();"))
        self.assertLess(append, gather.index("GatherFramePointLights("))

    def test_gbuffer_finish_codec_preserves_legacy_channels(self):
        static = read(ROOT / "res/shaders/static_asset.frag")
        self.assertIn('#include "gbuffer_finish.glsl"', static)
        self.assertIn('#include "gbuffer_finish.glsl"', self.lighting)
        for name in ("static_asset", "g_buffer"):
            source = read(ROOT / "res/shaders" / (name + ".frag"))
            self.assertIn("filteredRoughness(", source)
        self.assertIn("specularOcclusion(", self.lighting)
        self.assertIn("diagnosticSpecular + ambientSpecular * skyVis", self.lighting)

    def test_authored_glow_bloom_knee_preserves_binary16_steps(self):
        storage = read(CLIENT / "rendering/rhi/gl/GBufferDraw.cpp")
        self.assertIn('{"gbuffer_authored", "gbuffer.authored_emission", AttachmentAspect::Color5, '
                      'StorageFormat::RGBA16F}',
                      compact(storage))
        backend = read(CLIENT / "rendering/rhi/gl/ResourceStorage.cpp")
        self.assertIn("case StorageFormat::RGBA16F: return {GL_RGBA16F, GL_RGBA, GL_FLOAT};",
                      compact(backend))
        self.assertIn("gAuthoredSurface = vec4(0.0);", self.fragment)
        post = read(ROOT / "res/shaders/post.frag")
        constants = dict(re.findall(r"const float BLOOM_(THRESHOLD|KNEE) = ([0-9.]+);", post))
        threshold, knee = float(constants["THRESHOLD"]), float(constants["KNEE"])

        def half(value):
            return struct.unpack("<e", struct.pack("<e", value))[0]

        def extract(peak):
            over = max(0, half(peak) - threshold)
            return half(over ** 2 / (4 * knee) if over < 2 * knee else over - knee)

        self.assertEqual([extract(x) for x in (.5, 1, 1.25, 1.5, 2)],
                         [0, 0, .03125, .125, .5])
        # Binary16 has ten fraction bits. Check every representable source in
        # (1, 2] before spatial filtering, gain and display quantization.
        previous = 0
        for step in range(1, 1025):
            peak = 1 + step / 1024
            kept = extract(peak)
            self.assertGreater(kept, previous, peak)
            previous = kept

    def test_off_shader_bytes_keep_the_fixed_production_oracles(self):
        def without_guard(source, guard):
            pattern = re.compile(r"^#ifdef " + guard + r"\n(.*?)^#endif\n", re.M | re.S)
            for match in pattern.finditer(source):
                self.assertNotRegex(match.group(1), r"^#(?:if|else)")
            return pattern.sub("", source)

        def fingerprint(source):
            value = 14695981039346656037
            for byte in source.encode("utf-8"):
                value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
            return value

        self.assertEqual(fingerprint(without_guard(self.lighting, "LUMIN_DIAG_CONTRIBUTIONS")),
                         0xf38524ce78dc9237)
        self.assertEqual(fingerprint(without_guard(self.fragment, "LUMIN_DIAG_SURFACE")),
                         0xde49c39dd79be05c)

    def test_ground_contact_runs_on_solid_props_only(self):
        pipeline = read(ROOT / "src/luminumbra_client/rendering/RenderPipeline.cpp")
        stage = block(pipeline, "void RenderPipeline::execute_stage_gbuffer(")
        self.assertLess(stage.index("prepare_ground_contact(camera);"), stage.index("make_gbuffer_context("))
        prepare = block(pipeline, "void RenderPipeline::prepare_ground_contact(")
        self.assertIn("!m_far_world_paired &&", prepare)
        self.assertLess(prepare.index("m_scene_textures.bind_ground_patch();"), prepare.rindex("contact = {"))
        passes = ROOT / "src/luminumbra_client/rendering/passes"
        instanced = block(read(passes / "GBufferPass.cpp"), "void UploadStaticFrameUniforms(")
        self.assertIn("UploadGroundContact(*shader, ctx.surface_weather, kInstancedContactBand);", instanced)
        self.assertEqual(read(passes / "GBufferPass.cpp").count("UploadGroundContact("), 1,
                         "terrain and creatures must not take on a soil skirt")
        self.assertIn("UploadGroundContact(", read(passes / "StaticDrawPass.cpp"))
        shader = read(ROOT / "res/shaders/g_buffer.frag")
        self.assertRegex(shader, r"if \(u_alphaTest == 0 &&\s+propContact\(")

    def test_grain_is_set_on_every_solid_static_draw(self):
        source = read(ROOT / "src/luminumbra_client/rendering/rhi/gl/StaticDraw.cpp")
        solid = source[source.index("const LibraryObject* bound = nullptr;"):]
        solid = solid[:solid.index("++batch.stats.draws;")]
        # Unconditional, so one draw's grain never carries over to the next.
        self.assertRegex(solid, r"\n        grain_parameters\(program, grain\);\n        submit\(batch,")
        self.assertLess(solid.index("glBindTextureUnit(grain_unit"), solid.index("grain_parameters("))
        restore = block(source, "~GlState()")
        self.assertIn("GL_TEXTURE0 + grain_unit", restore)

    def test_creature_coat_is_set_on_every_skinned_draw(self):
        client = ROOT / "src/luminumbra_client"
        skinned = block(read(client / "rendering/passes/GBufferPass.cpp"),
                        "void GBufferPass::geometry_pass_skinned_meshes(")
        # Unconditional, so one creature's coat never carries over to the next.
        self.assertRegex(skinned, r"\n            shader->setVec4\(\s*\"u_coat\",")
        self.assertLess(skinned.index('"u_coat"'), skinned.index("encoder.draw_skinned("))
        for path in ("main_client.cpp", "core/scenarios/CreatureSliceSmoke.cpp",
                     "core/scenarios/SkinnedMeshVisualSmoke.cpp"):
            source = read(client / path)
            self.assertEqual(source.count("tintB ="), source.count("coatStrength = coat.strength;"), path)
        # A coat must not cost the creature its settled snow or change its occlusion.
        lighting = read(ROOT / "res/shaders/lighting_pass.frag")
        self.assertIn("if (tag > 0.5 && finish.kind != COATED && !leaf) return;", lighting)
        self.assertIn("if (u_snowCover > 0.001 && MaterialID != 200u)\n"
                      "        settleSnow(authoredSurface.a,", lighting)
        self.assertIn("if (authored && finish.kind != COATED) ao *=", lighting)

    def test_live_prop_fire_reaches_cached_instances(self):
        source = read(ROOT / "src/luminumbra_client/rendering/passes/GBufferPass.cpp")
        refresh = block(source, "void GBufferPass::refresh_prop_fire(")
        self.assertIn("ApplyPropFire(cp.surface, registry, cp.entity, cp.authored_state);", refresh)
        self.assertRegex(source, r"prepare_static_props\([^;]*;[^{}]*(?:\{[^{}]*)?refresh_prop_fire\(registry\);")
        # The cache reuses slots, so a slot is recorded with its entry and leaves with it.
        self.assertRegex(source, r"m_staticPropSlots\.emplace\(entity, index\);"
                                 r"\s+if \(cp\.live_fire\)\s+m_fireProps\.push_back\(index\);")
        removed = block(source, "void GBufferPass::remove_static_prop(")
        self.assertRegex(removed, r"if \(cp\.live_fire\)\s+std::erase\(m_fireProps, slot\);\s+cp = \{\};")
        self.assertIn("m_fireProps.clear();", block(source, "void GBufferPass::clear_static_prop_cache("))

    def test_twilight_mist_density_retains_one_day_envelope(self):
        aerial = read(ROOT / "res/shaders/volumetric_lighting.frag")
        self.assertEqual(aerial.count("groundFog *= clamp(u_skyDayFactor, 0.0, 1.0);"), 1)
        cap = aerial.index("groundFog = clamp(groundFog, 0.0, 0.55);")
        self.assertLess(aerial.index("groundFog *= clamp(u_skyDayFactor"), cap)
        self.assertLess(cap, aerial.index("fog = max(fog, groundFog);"))
        self.assertLess(cap, aerial.index("float mistShare = clamp(groundFog /"))

    def test_lunar_fill_uses_the_shipping_terrain_and_foliage_paths(self):
        for path in ("lighting_pass.frag", "foliage.frag"):
            shader = read(ROOT / "res/shaders" / path)
            scale = re.search(r"const float kMoonKeyScale = ([0-9.]+);", shader)
            self.assertIsNotNone(scale)
            self.assertEqual(float(scale.group(1)), 0.26)
            self.assertIn("kMoonAlbedoDesaturation * moonAmbientWeight", shader)
        native = read(ROOT / "test/rendering/FarWorldFogGl_test.cpp")
        self.assertIn("ProductionMoonlitGroundIsDimAndKeepsMaterialChroma", native)
        self.assertIn("EXPECT_GE(luma, 28);", native)
        self.assertIn("EXPECT_LE(luma / day_luma, .49f)", native)

    def test_skybox_receives_the_actual_moon_phase(self):
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        sky = block(pipeline, "RenderContext RenderPipeline::make_skybox_context(")
        self.assertIn("ctx.moon_illumination = m_moonIllumination;", sky)
        dome = read(CLIENT / "rendering/passes/SkyboxPass.cpp")
        self.assertIn('setFloat("u_moonIllum", ctx.moon_illumination)', dome)
        for stage in ("skybox", "lighting"):
            context = block(pipeline, f"RenderContext RenderPipeline::make_{stage}_context(")
            self.assertIn("ctx.volumetric_quality = m_volumetric_quality;", context)
            upload = read(CLIENT / f"rendering/passes/{stage.title()}Pass.cpp")
            self.assertIn('setInt("u_nightDetail", ctx.volumetric_quality > 0 ? 1 : 0)', upload)

    def test_lunar_albedo_retains_material_chroma_in_both_shipping_paths(self):
        for path in ("lighting_pass.frag", "foliage.frag"):
            shader = read(ROOT / "res/shaders" / path)
            self.assertIn("const float kMoonAlbedoDesaturation = 0.40;", shader)
            self.assertIn("kMoonAlbedoDesaturation * moonAmbientWeight", shader)
        native = read(ROOT / "test/rendering/FarWorldFogGl_test.cpp")
        self.assertIn("EXPECT_GE(255 * (actual.g - std::max(actual.r, actual.b)), 6);", native)

    def test_compute_regression_source_pin_matches_the_production_shader(self):
        import hashlib
        inventory = json.loads(read(ROOT / "test/rendering/shader_scenes/scenes.json"))
        self.assertEqual(set(inventory["regression_inputs"]),
                         {"res/shaders/cloud_shadow.comp", "res/shaders/water_motion.vert",
                          "res/shaders/froxel_inject.comp", "res/shaders/water.frag",
                          "res/shaders/skinned_mesh.vert", "res/shaders/shadow_map.vert",
                          "res/shaders/volumetric_lighting.frag"})
        for path, expected in inventory["regression_inputs"].items():
            self.assertEqual(hashlib.sha256(read(ROOT / path).encode()).hexdigest(), expected)

    def test_froxel_sun_visibility_filters_and_floors_comparisons(self):
        shader = read(ROOT / "res/shaders/froxel_inject.comp")
        self.assertIn("const float kSunVisibilityFloor = 0.25;", shader)
        self.assertIn("kFilterRadiusFroxels", shader)
        self.assertIn("kBiasTexels", shader)
        self.assertNotIn("(proj.z - 0.002 > occDepth)", shader)


class FroxelShadowFetchBudget(unittest.TestCase):
    MAX_SHADOW_FETCHES_PER_FROXEL = 6
    FETCH_BUDGET = {"u_shadowCascades": 5, "u_shadowTintCascades": 1}
    PROFILE_BUDGET = {0: 0, 1: 6}
    GUARD = "if (sigma * sunPeak * kPhaseHGPeak >= kShadowSkipError) {"

    @staticmethod
    def strip_comments(source):
        return re.sub(r"//[^\n]*|/\*.*?\*/", lambda match: " " * len(match.group()),
                      source, flags=re.S)

    def brace_end(self, source, start):
        self.assertEqual(source[start], "{")
        depth = 1
        for index in range(start + 1, len(source)):
            depth += (source[index] == "{") - (source[index] == "}")
            if depth == 0:
                return index
        self.fail("Unclosed GLSL block")

    def analyse(self, source):
        """Count worst-case fetches, following the one gated depth-helper call."""
        source = self.strip_comments(source)
        functions = {}
        for match in re.finditer(r"\b(?:void|float|vec[234])\s+(\w+)\s*\([^;{}]*\)\s*\{", source):
            start = match.end() - 1
            functions[match[1]] = (start, self.brace_end(source, start))
        self.assertIn("main", functions)
        self.assertIn("froxelSunVisibility", functions)
        main_start, main_end = functions["main"]
        helper_start, helper_end = functions["froxelSunVisibility"]
        self.assertEqual(source.count(self.GUARD), 1, "Missing unique shadow contribution gate")
        gate_start = source.index(self.GUARD) + len(self.GUARD) - 1
        gate_end = self.brace_end(source, gate_start)
        self.assertTrue(main_start < gate_start < gate_end < main_end)
        calls = list(re.finditer(r"\bfroxelSunVisibility\s*\(", source))
        main_calls = [call for call in calls if main_start < call.start() < main_end]
        self.assertEqual(len(main_calls), 1, "Depth helper must be called exactly once from main")
        self.assertEqual(len(calls), 2, "Only the definition and main's call are allowed")
        self.assertTrue(gate_start < main_calls[0].start() < gate_end,
                        "Depth helper call escaped the shadow gate")
        self.assertIn("textureSize(u_shadowCascades, 0)", source[gate_start:gate_end])
        self.assertEqual(source.count("textureSize(u_shadowCascades, 0)"), 1)

        constants = dict(re.findall(r"\bconst\s+int\s+(\w+)\s*=\s*(\d+)\s*;", source))
        loops = []
        for match in re.finditer(
                r"\bfor\s*\(\s*int\s+tap\s*=\s*0\s*;\s*tap\s*<\s*(\w+)\s*;"
                r"\s*\+\+tap\s*\)\s*\{", source):
            bound = match[1]
            self.assertTrue(bound.isdecimal() or bound in constants, "Unresolved tap bound")
            count = int(bound if bound.isdecimal() else constants[bound])
            self.assertGreater(count, 0)
            start = match.end() - 1
            loops.append((start, self.brace_end(source, start), count))
        # Refuse unmodelled loops rather than silently undercounting their fetches.
        self.assertEqual(len(loops), len(re.findall(r"\b(?:for|while|do)\b", source)))

        def multiplier(position):
            return math.prod(count for start, end, count in loops if start < position < end)

        self.assertEqual(multiplier(main_calls[0].start()), 1)
        fetches = dict.fromkeys(self.FETCH_BUDGET, 0)
        # Size/query operations inspect metadata, not shadow samples. Include all
        # texture/gather/projected/offset/gradient and texelFetch overload families.
        sampler_calls = re.finditer(
            r"\b(?:texture(?!Size\b|Query\w*\b)\w*|texelFetch\w*)\s*\(\s*(u_shadow\w*)\b",
            source)
        for call in sampler_calls:
            self.assertIn(call[1], fetches, "Unbudgeted shadow sampler")
            in_helper = helper_start < call.start() < helper_end
            if not in_helper:
                self.assertTrue(gate_start < call.start() < gate_end,
                                "Shadow fetch escaped the contribution gate")
            fetches[call[1]] += multiplier(call.start())
        for sampler, budget in self.FETCH_BUDGET.items():
            self.assertLessEqual(fetches[sampler], budget, f"{sampler} fetch budget exceeded")
        self.assertLessEqual(sum(fetches.values()), self.MAX_SHADOW_FETCHES_PER_FROXEL)

        def scalar(name):
            match = re.search(r"\bconst float " + name + r"\s*=\s*([\d.eE+-]+)\s*;", source)
            self.assertIsNotNone(match, name)
            return float(match[1])

        self.assertEqual(scalar("kShadowSkipError"), 1.0e-5)
        self.assertEqual(scalar("kSkippedSunVisibility"), 0.625)
        peak = scalar("kPhaseHGPeak")
        self.assertEqual(peak, 0.2112)
        phase = block(source, "float phaseHG(")
        g = float(re.search(r"const float g\s*=\s*([\d.]+);", phase)[1])
        actual_peak = (1 - g * g) / (4 * math.pi * (1 - g) ** 3)
        self.assertGreaterEqual(peak, actual_peak)
        self.assertLess(peak - actual_peak, 1e-3)
        return fetches

    def test_shipping_fetch_budget_and_zero_fetch_skip_path(self):
        source = read(ROOT / "res/shaders/froxel_inject.comp")
        self.assertEqual(self.analyse(source), self.FETCH_BUDGET)

    def test_profile_budget_covers_every_accepted_quality(self):
        self.assertEqual(self.PROFILE_BUDGET, {0: 0, 1: self.MAX_SHADOW_FETCHES_PER_FROXEL})
        inject = block(read(CLIENT / "rendering/passes/FroxelPass.cpp"),
                       "bool FroxelPass::execute_inject(")
        disabled = "if (ctx.volumetric_quality <= 0)"
        self.assertEqual(compact(block(inject, disabled)), "return true;")
        self.assertLess(inject.index(disabled), inject.index(".dispatch("))
        # The disabled profile returns before initialization or any GL work.
        self.assertLess(inject.index(disabled), inject.index("ensure_initialized"))
        self.assertNotRegex(inject[:inject.index(disabled)], r"\bgl[A-Z]\w*\s*\(")
        presets = self.strip_comments(read(ROOT / "src/luminumbra_common/core/GraphicsPresets.cpp"))
        ultra = block(presets, "constexpr GraphicsValues kUltraRevision1")
        self.assertRegex(ultra, r"\.volumetric_quality\s*=\s*1,")
        revision1 = block(presets, "constexpr auto kRevision1")
        self.assertRegex(revision1, r"std::array values\{kUltraRevision1, kUltraRevision1, "
                         r"kUltraRevision1, kUltraRevision1\};")
        self.assertEqual(re.findall(r"values\[(\d+)\]\.volumetric_quality\s*=\s*(\d+);",
                                    revision1), [("0", "0"), ("1", "0")])
        revision4 = block(presets, "constexpr auto kRevision4")
        self.assertRegex(revision4, r"auto values\s*=\s*kRevision1;")
        self.assertNotIn("volumetric_quality", revision4)
        header = read(ROOT / "src/luminumbra_common/core/GraphicsPresets.h")
        revision5 = block(presets, "constexpr auto kRevision5")
        self.assertRegex(revision5, r"auto values\s*=\s*kRevision4;")
        self.assertNotIn("volumetric_quality", revision5)
        revision6 = block(presets, "constexpr auto kRevision6")
        self.assertRegex(revision6, r"auto values\s*=\s*kRevision5;")
        self.assertNotIn("volumetric_quality", revision6)
        self.assertRegex(header, r"kGraphicsPresetRevision\s*=\s*6;")
        validation = re.findall(r'if \(key == "volumetric_quality" && (.*?)\)\s*\{', presets)
        self.assertEqual(validation, ["(*number == 0.0 || *number == 1.0)"],
                         "A new volumetric quality level needs its own row in the froxel "
                         "shadow-fetch budget")

    def test_budget_and_gate_reject_mutations(self):
        source = read(ROOT / "res/shaders/froxel_inject.comp")
        tint_fetch = "sunTint = texture(u_shadowTintCascades, vec3(proj.xy, ci)).rgb;"
        mutations = {
            "sixth tap": source.replace("tap < 5", "tap < 6"),
            "nine taps": source.replace("tap < 5", "tap < 9"),
            "gather": source.replace(tint_fetch, tint_fetch +
                                    "\ntextureGather(u_shadowCascades, vec3(proj.xy, ci));"),
            "extra tint": source.replace(tint_fetch, tint_fetch + "\n" + tint_fetch),
            "escaped fetch": source.replace(tint_fetch, "").replace(
                self.GUARD, "texture(u_shadowTintCascades, vec3(0.5));\n" + self.GUARD),
            "missing gate": source.replace(self.GUARD, "{"),
        }
        for name, mutated in mutations.items():
            with self.subTest(mutation=name):
                self.assertNotEqual(source, mutated)
                with self.assertRaises(AssertionError):
                    self.analyse(mutated)

    def test_analyser_resolves_constant_loop_bounds_and_ignores_comments(self):
        source = read(ROOT / "res/shaders/froxel_inject.comp")
        source = source.replace("tap < 5", "tap < kTapCount")
        source = "const int kTapCount = 5;\n" + source
        source += "\n// textureGather(u_shadowCascades, vec3(0.5));\n"
        source += "/* texture(u_shadowTintCascades, vec3(0.5)); */\n"
        self.assertEqual(self.analyse(source), self.FETCH_BUDGET)
        with self.assertRaises(AssertionError):
            self.analyse(source.replace("kTapCount = 5", "kTapCount = 9"))


class LaterDiagnosticSubmissionWiring(unittest.TestCase):
    """Guard original submissions, disabled rendering and continuation refusals."""

    def setUp(self):
        self.source = read(CLIENT / "rendering/rhi/gl/DiagnosticTargets.cpp")
        self.attach = block(self.source, "bool GBufferDiagnosticCapture::attach_target(")

    def test_deferred_only_policy_requires_an_admitted_frame_and_is_not_a_default(self):
        header = read(CLIENT / "rendering/RenderPipeline.h")
        source = read(CLIENT / "rendering/RenderPipeline.cpp")
        render = block(source, "void RenderPipeline::render_frame(")
        predicate = re.search(r"const bool deferred_only_capture\s*=\s*(.*?);", render, re.S).group(1)
        for admitted in (False, True):
            for policy in (0, 1, 99):
                self.assertEqual(cpp_expression(predicate, diagnostic_frame=admitted,
                                               capture_policy=policy,
                                               **{"DiagnosticCapturePolicy::DeferredOnlyFixedSite": 1}),
                                 admitted and policy == 1)
        self.assertIn("DiagnosticCapturePolicy capture_policy = DiagnosticCapturePolicy::Complete", compact(header))
        self.assertIn("bool deferred_only_capture = false", header)
        self.assertIn("dispatch_stages(camera, deferred_only_capture);", render)
        refusal = block(render, "if (auto* scope = GBufferDiagnosticCapture::Current();")
        self.assertIn("diagnostic_frame && scope && !deferred_only_capture", render)
        for reason in ("later_deferred_contributors", "forward_contributors"):
            self.assertIn(f'scope->unsupported("{reason}")', refusal)
        end = block(source, "void RenderPipeline::end_diagnostic_capture()")
        self.assertIn("m_diagnostic_deferred_only = false;", end)
        manifest = block(source, "CaptureManifestInput RenderPipeline::diagnostic_capture_manifest()")
        self.assertIn('input.render_settings["capture_policy"] = "deferred_only_fixed_site";',
                      block(manifest, "if (m_diagnostic_deferred_only)"))
        self.assertIn("m_diagnostic_deferred_only = deferred_only_capture;", render)
        # Parity and paired replay call the default dispatcher, so policy cannot leak.
        self.assertEqual(source.count("dispatch_stages(camera, deferred_only_capture)"), 1)
        dispatch = block(source, "void RenderPipeline::dispatch_stages(")
        reset = block(dispatch, "if (!deferred_only_capture && m_diagnostic_deferred_only)")
        self.assertIn("end_diagnostic_capture();", reset)
        self.assertLess(dispatch.index("end_diagnostic_capture();"),
                        dispatch.index("DebugViewPass::controls()"))

    def test_deferred_only_dispatch_omits_every_unsupported_producer_before_submission(self):
        source = read(CLIENT / "rendering/RenderPipeline.cpp")
        dispatch = block(source, "void RenderPipeline::dispatch_stages(")
        predicate = re.search(r"if \((deferred_only_capture &&.*?)\) \{", dispatch, re.S).group(1)
        omitted = {"plant_procgen", "ground_decals", "water", "waterfall",
                   "glass_oit_accum", "glass_oit_resolve", "foliage", "particles",
                   "weather_opaque_snapshot", "weather_overlay"}
        table = block(source, "RenderPipeline::stage_executor_table()")
        stages = re.findall(r'\{"(\w+)", &RenderPipeline::execute_stage_\w+\}', table)
        self.assertGreater(len(stages), len(omitted))
        bindings = {"&RenderPipeline::execute_stage_" + name: name for name in omitted}
        for enabled in (False, True):
            for stage in stages:
                self.assertEqual(cpp_expression(predicate, fn=stage,
                                               deferred_only_capture=enabled, **bindings),
                                 enabled and stage in omitted, stage)
        skip = block(dispatch, "if (deferred_only_capture &&")
        self.assertIn("record_frame_stage(node.c_str());", skip)
        self.assertIn("finish_gbuffer_stage();", block(skip,
                      "if (fn == &RenderPipeline::execute_stage_plant_procgen)"))
        self.assertIn("continue;", skip)
        self.assertLess(dispatch.index("if (deferred_only_capture &&"),
                        dispatch.index("(this->*fn)(camera);"))
        self.assertIn("finish_gbuffer_stage();", block(source,
                      "void RenderPipeline::execute_stage_plant_procgen("))
        epilogue = block(source, "void RenderPipeline::finish_gbuffer_stage()")
        self.assertLess(epilogue.index("end_gpu_pass_timer(GpuTimerPass::GBuffer);"),
                        epilogue.index("Rhi::FrameStages::finish_gbuffer();"))
        stages = read(CLIENT / "rendering/rhi/gl/FrameStages.cpp")
        cleanup = block(stages, "void finish_gbuffer()")
        self.assertLess(cleanup.index("glBindVertexArray(0);"),
                        cleanup.index("glDisable(GL_CULL_FACE);"))
        native = read(ROOT / "test/rendering/pass_context_test.cpp")
        self.assertIn("TEST(PassContext, DeferredOnlyDiagnosticPolicyOmitsUnsupportedDrawsForOneAdmittedFrame)",
                      compact(native))

    def test_water_visibility_is_invalidated_before_every_frame_admission(self):
        source = read(CLIENT / "rendering/RenderPipeline.cpp")
        render = block(source, "void RenderPipeline::render_frame(")
        reset = "m_water_pass->invalidate_visibility();"
        self.assertLess(render.index(reset), render.index("if (!m_started)"))
        self.assertLess(render.index(reset), render.index("prepare_frame("))
        water = read(CLIENT / "rendering/passes/WaterPass.h")
        self.assertEqual(compact(block(water, "void invalidate_visibility()")),
                         "m_visibility_mask = {};")
        accessor = block(source, "const WaterVisibilityMask& RenderPipeline::water_visibility_mask()")
        self.assertIn("return m_water_pass->visibility_mask();", accessor)
        self.assertIn("TEST(PassContext, OmittedWaterInvalidatesVisibilityAcrossPolicyAndIsolationChanges)",
                      compact(read(ROOT / "test/rendering/pass_context_test.cpp")))

    def test_prepared_glass_meshes_schedule_both_stages_without_a_pane_vao(self):
        source = read(CLIENT / "rendering/RenderPipeline.cpp")
        plan = block(source, "RenderPipeline::plan_frame_passes() const")
        work = re.search(r"facts.glass_has_work\s*=\s*([^;]+);", plan).group(1)
        for empty, vao, mesh in itertools.product((False, True), repeat=3):
            inputs = {"m_glass_pane_items.empty()": empty, "m_scene.glass()": vao,
                      "m_gbuffer_pass->static_glass()": mesh}
            self.assertEqual(cpp_expression(work, **inputs), mesh or (not empty and vao), inputs)
        for stage in ("accum", "resolve"):
            execute = block(source, "void RenderPipeline::execute_stage_glass_oit_" + stage + "(")
            self.assertLess(execute.index("input.meshes = m_gbuffer_pass->static_glass();"),
                            execute.index("m_glass_oit_pass->execute_" + stage + "("))
        deferred = block(read(CLIENT / "rendering/passes/GBufferPass.cpp"), "GBufferPass::execute(")
        self.assertLess(deferred.index("m_static_glass = {};"), deferred.index("m_authored_pass->Render("))
        self.assertLess(deferred.index("m_authored_pass->Render("), deferred.index("m_static_glass = authored_stats.glass;"))

    def test_glass_replay_admits_only_complete_resources_before_any_mutation(self):
        source = read(CLIENT / "rendering/RenderPipeline.cpp")
        pair = block(source, "bool RenderPipeline::render_far_world_off_pair(")
        marker = "if (!m_glass_pane_items.empty() && !m_scene.glass())"
        self.assertEqual(compact(block(pair, marker)), "return false;")
        predicate = re.search(r"if \((\(!m_glass_pane_items.empty\(\).*?)\) \{", pair, re.S).group(1)
        resources = ("m_glass_oit_pass->has_targets()",
                     "m_glass_oit_pass->accum_shader()",
                     "m_glass_oit_pass->accum_shader()->IsValid()",
                     "m_glass_oit_pass->resolve_shader()",
                     "m_glass_oit_pass->resolve_shader()->IsValid()",
                     "m_scene.screen()")
        for empty, mesh in itertools.product((False, True), repeat=2):
            for values in itertools.product((False, True), repeat=len(resources)):
                bindings = dict(zip(resources, values))
                bindings["m_glass_pane_items.empty()"] = empty
                bindings["m_gbuffer_pass->static_glass()"] = mesh
                self.assertEqual(cpp_expression(predicate, **bindings),
                                 (not empty or mesh) and not all(values), (empty, mesh, values))
        self.assertEqual(compact(block(pair, "if ((!m_glass_pane_items.empty()")), "return false;")
        self.assertLess(pair.index(resources[0]), pair.index("RunFarWorldReplay("))
        self.assertLess(pair.index(marker), pair.index("RunFarWorldReplay("))
        self.assertLess(pair.index(resources[1]), pair.index(resources[2]))
        self.assertLess(pair.index(resources[3]), pair.index(resources[4]))
        glass = read(CLIENT / "rendering/passes/GlassOitPass.h")
        self.assertEqual(compact(block(glass, "bool has_targets() const")),
                         "return static_cast<bool>(m_targets.handle());")
        adapter = read(CLIENT / "rendering/rhi/gl/GlassDraw.cpp")
        publish = block(adapter, "bool GlassTargets::create(")
        guard = "if (!storage->create_targets(depth, offered) || !storage->ready())"
        self.assertIn("return false;", block(publish, guard))
        self.assertLess(publish.index(guard), publish.index("handle_ = glass_targets().insert("))
        targets = re.search(r"return (.*?);", block(adapter, "bool ready() const")).group(1)
        for values in itertools.product((0, 1), repeat=3):
            self.assertEqual(cpp_expression(targets, **dict(zip(
                ("m_fbo", "m_accum_tex", "m_reveal_tex"), values))), all(values))
        self.assertIn("TEST(PassContext, PairedReplayRefusesColdGlassWithoutChangingReducedCapture)",
                      compact(read(ROOT / "test/rendering/pass_context_test.cpp")))

    @staticmethod
    def without_diagnostics(source):
        while "#ifdef LUMIN_DIAG_IDS\n" in source:
            start = source.index("#ifdef LUMIN_DIAG_IDS\n")
            end = source.index("#endif\n", start)
            alternate = source.find("#else\n", start, end)
            if alternate >= 0:
                source = source[:start] + source[alternate + 6:end] + source[end + 7:]
            else:
                # Identity declarations introduce one separator absent from the base.
                if source[start - 2:start] == "\n\n":
                    start -= 1
                source = source[:start] + source[end + 7:]
        return source

    def test_empty_forward_passes_do_not_invalidate_scenario_capture(self):
        owner = block(read(CLIENT / "rendering/DiagnosticReadback.h"),
                      "explicit DiagnosticFrameCapture(")
        self.assertIn("GBufferDiagnosticCapture>(targets_, draws_)", owner)
        for name, sequence in (("WaterPass", "input.draw_items"),
                               ("WaterfallPass", "m_live_factors")):
            with self.subTest(producer=name):
                source = read(CLIENT / f"rendering/passes/{name}.cpp")
                draw = block(source, f"{name}::execute(")
                if name == "WaterPass":
                    self.assertIn(f"{sequence}.begin(), {sequence}.end()", compact(draw))
                    self.assertIn("capture->write_current(", draw)
                    setup = block(draw, "if (auto* capture = GBufferDiagnosticCapture::Current(); capture && water_draws)")
                    self.assertIn("Rhi::attach_forward(", setup)
                    self.assertEqual(draw.count("Rhi::attach_forward("), 1)
                    self.assertIn("draw_shader = capture->variant(draw_shader, false)", setup)
                    selection = block(draw, "const bool water_draws =")
                    self.assertIn("return WaterPreparationDrawConsumes(item.element_count);", selection)
                    helper = read(CLIENT / "rendering/passes/WaterPass.h")
                    predicate = re.search(r"return (.*?);", block(helper, "bool WaterPreparationDrawConsumes("), re.S).group(1)
                    adapter = read(CLIENT / "rendering/rhi/gl/WaterDraw.cpp")
                    conversion = block(adapter, "GLsizei WaterElementCount(")
                    refusal = re.search(r"if \((.*?)\) \{", conversion).group(1)
                    self.assertIn("return 0;", block(conversion, "if ("))
                    self.assertIn("return static_cast<GLsizei>(count);", conversion)
                    loop = block(adapter, "WaterDrawStats submit(")
                    self.assertIn("const GLsizei count = WaterElementCount(item.element_count);", loop)
                    self.assertIn("continue;", block(loop, "if (count == 0)"))
                    cases = ((), (0,), (2**32 - 1,), (0, 2**32 - 1),
                             (0, 2**32 - 1, 3), (3, 0, 2**32 - 1), (2**31 - 1,))
                    for counts in cases:
                        selected = []
                        for count in counts:
                            invalid = cpp_expression(refusal, **{
                                "count": count,
                                "static_cast<u32>(std::numeric_limits<GLsizei>::max())": 2**31 - 1})
                            admitted = cpp_expression(compact(predicate), **{
                                "elements": count,
                                "static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())": 2**31 - 1})
                            self.assertEqual(admitted, count != 0 and not invalid)
                            selected.append(admitted)
                        self.assertEqual(any(selected), any(0 < count <= 2**31 - 1 for count in counts))
                else:
                    adapter = read(CLIENT / "rendering/rhi/gl/WaterfallDraw.cpp")
                    submit = block(adapter, "bool Gl::draw_waterfalls(")
                    setup = block(submit, "if (auto* capture = GBufferDiagnosticCapture::Current())")
                    gate = block(setup, "if (!draw.sheets.empty())")
                    self.assertIn("diagnostic_attachment.emplace(", gate)
                    self.assertIn("program = capture->variant(draw.diagnostic_source, false)->handle()", gate)
                    self.assertEqual(submit.count("diagnostic_attachment.emplace("), 1)
                    self.assertIn("capture->write_current(", submit)
                    self.assertIn("while (!sheets.empty() && sheets.front().index < end)", submit)
                    self.assertIn("auto sheets = draw.sheets;", submit)
                    self.assertIn(".sheets = m_visible", draw)
                    self.assertLess(draw.index("m_visible.clear()"), draw.index("if (live < 0.02f)"))
                    self.assertLess(draw.index("continue;"), draw.index("m_visible.push_back({i, uniforms})"))
                    self.assertIn("AnyLiveSheet(m_live_factors)", draw)
                    predicate_body = block(source, "bool AnyLiveSheet(")
                    self.assertIn("std::any_of(", predicate_body)
                    self.assertIn("live_factors.begin(), live_factors.end()", compact(predicate_body))
                    predicate = re.search(r"return (.*?);", block(predicate_body, "[](float live)")).group(1)
                    skip = re.search(r"if \((live .*?)\) \{", draw).group(1)
                    self.assertIn("continue;", block(draw, "if (live < 0.02f)"))
                    for factors in ((), (0,), (0.019,), (0.02,), (0, 1), (1, 0),
                                    (math.nan,), (-math.inf,), (math.inf,)):
                        selected = [cpp_expression(re.sub(r"(?<=\d)f\b", "", predicate), live=value)
                                    for value in factors]
                        submitted = [not cpp_expression(re.sub(r"(?<=\d)f\b", "", skip), live=value)
                                     for value in factors]
                        self.assertEqual(selected, submitted)
        glass = block(read(CLIENT / "rendering/passes/GlassOitPass.cpp"),
                      "void GlassOitPass::execute_accum(")
        self.assertIn("input.glass_items && !input.glass_items->empty() && input.pane", compact(glass))
        self.assertIn("return;", block(glass, "if (!panes && !input.meshes)"))
        self.assertLess(glass.index("if (!panes && !input.meshes)"),
                        glass.index("graphics().draw_glass("))

    def test_plant_materials_exclude_emissive_markers(self):
        source = read(ROOT / "res/shaders/plant_procgen.frag")
        draw = block(source, "void main()")
        self.assertIn("float emissive = 0.0;", draw)
        self.assertIn("material = kLeafMaterial;", block(draw, "if (leaf)"))
        self.assertIn("material = kBarkMaterial;", block(draw, "else if (bark)"))
        self.assertEqual(draw.count("u_markerEmissive"), 1)
        self.assertIn("u_markerEmissive", block(draw, "} else {"))
        self.assertIn("bool leaf = fs_in.UV.x > 0.5;", draw)
        self.assertIn("bool bark = fs_in.UV.x < -0.5;", draw)

    def test_plant_and_decal_keep_shipping_shaders_when_disabled(self):
        import hashlib
        for name, expected in (
                ("plant_procgen", "928d599df7e233bd8382ab41b4349145b89574b671c84a4d37d30f71eecff172"),
                ("scent_decal", "9e009e1033839c634a2bdaa6547a4d6844e884bcb823370ccbfc743f9b7d9df4")):
            path = f"res/shaders/{name}.frag"
            source = read(ROOT / path)
            self.assertEqual(hashlib.sha256(self.without_diagnostics(source).encode()).hexdigest(),
                             expected)
            self.assertIn("layout (location = 6) out uvec4 gDiagnosticIds;", source)
            self.assertIn("gDiagnosticIds = u_diagnosticIds;", source)

    def test_disabled_submissions_preserve_original_uniforms_and_draw_arguments(self):
        # Pin the entire immediate writer, including both diagnostic and ordinary paths.
        for name, expected in (("PlantProcgenPass", 0x64a031196ac79a17),
                               ("GroundDecalPass", 0x60310e8c103e3c5c)):
            source = read(CLIENT / f"rendering/passes/{name}.cpp")
            draw = "{" + block(source, f"void {name}::execute(") + "}"
            digest = 14695981039346656037
            for byte in re.sub(r"\s+", "", draw).encode():
                digest = ((digest ^ byte) * 1099511628211) & ((1 << 64) - 1)
            self.assertEqual(digest, expected)
            self.assertLess(draw.index("m_draw.prepare("), draw.index("capture->variant("))
            self.assertIn("draw->program = draw_shader->handle()", draw)
            self.assertLess(draw.index("Rhi::ParameterWriter(write)"), draw.index("draw_scene(*draw)"))
        scene = read(CLIENT / "rendering/rhi/gl/SceneDraw.cpp")
        encode = block(scene, "bool Gl::draw_scene(")
        self.assertLess(encode.index("d.write(d.program)"), encode.index("issue(primitives"))
        for kind, call in (("Indexed", "glDrawElements"), ("Array", "glDrawArrays")):
            issue = block(scene, f"void issue(GLenum mode, {kind}Range range, bool stage)")
            self.assertEqual(len(re.findall(r"AttributedGl::Submit\(\s*" + call + ",", issue)), 1)

    def test_plant_attributes_one_original_uploaded_batch(self):
        draw = block(read(CLIENT / "rendering/passes/PlantProcgenPass.cpp"),
                     "void PlantProcgenPass::execute(")
        for early in ("if (!m_enabled || index_count() == 0)",
                      "if (!m_shader || !m_shader->IsValid())"):
            self.assertLess(draw.index(early), draw.index("GBufferDiagnosticAttachment"))
            self.assertIn("return;", block(draw, early))
        setup = block(read(CLIENT / "rendering/rhi/gl/PlantDraw.cpp"), "PlantDraw::prepare(")
        for text in ("Gl::Resources::inherited_target(", "GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME",
                     "buffer.images[0] = Gl::Resources::import_texture(",
                     "diagnostic_attachment.emplace(buffer,", "IndexedRange{count_}"):
            self.assertIn(text, setup)
        self.assertIn("capture->variant(draw_shader, false)", draw)
        identity = draw[draw.index("const std::string mesh_key"):]
        for text in ("std::to_string(signature())", "std::to_string(index_count())",
                     '.shader_variant = "plant_procgen"', ".pass = DiagnosticPass::GBuffer",
                     ".generated_mesh = mesh_key"):
            self.assertIn(text, identity)
        self.assertLess(identity.index("capture->write("), identity.index("draw_scene(*draw)"))
        self.assertEqual(draw.count("draw_scene(*draw)"), 1)

    def test_decal_uses_forward_storage_and_discards_noncontributors(self):
        draw = block(read(CLIENT / "rendering/passes/GroundDecalPass.cpp"),
                     "void GroundDecalPass::execute(")
        setup = block(read(CLIENT / "rendering/rhi/gl/DecalDraw.cpp"), "DecalDraw::prepare(")
        self.assertIn("diagnostic_attachment.emplace(Gl::Resources::name(registry, target),", setup)
        self.assertIn("Gl::Resources::name(registry, inputs.position)", setup)
        self.assertIn("ArrayRange{3}", setup)
        self.assertIn('capture->variant(draw_shader, false)', draw)
        self.assertIn(".pass = DiagnosticPass::Forward", draw)
        self.assertIn('.generated_mesh = "scent-decal/fullscreen-triangle"', draw)
        self.assertLess(draw.index("capture->write_current("), draw.index("draw_scene(*draw)"))
        self.assertEqual(draw.count("draw_scene(*draw)"), 1)
        shader = read(ROOT / "res/shaders/scent_decal.frag")
        guarded = re.findall(r"#ifdef LUMIN_DIAG_IDS\n(.*?)#else\n", shader, re.S)
        self.assertEqual(len(guarded), 4)
        for fragment in guarded:
            self.assertIn("discard;", fragment)
        for condition in ("!farWorldPosition(gPosition, gDepth, TexCoords, viewPos)",
                          "dot(viewPos, viewPos) < 1e-8", "intensity <= 0.0025"):
            self.assertIn(f"if ({condition}) {{ discard; }}", shader)
        self.assertLess(shader.rindex("discard;"), shader.index("gDiagnosticIds ="))

    def test_continuations_preserve_ids_and_original_color_routing(self):
        self.assertIn("const bool already_captured = forward ? state_->forward_captured : state_->captured",
                      self.attach)
        clear = block(self.attach, "if (!already_captured)")
        self.assertIn("glClearTexImage(", clear)
        self.assertIn("state_->attachment_lease.texture()", clear)
        self.assertEqual(self.attach.count("glClearTexImage("), 1)
        self.assertLess(self.attach.index("if (!complete)"),
                        self.attach.index("if (!already_captured)"))
        routing = block(self.attach, "if (forward || already_captured)")
        for text in ("auto forward_buffers = state_->buffers", "forward_buffers[6] = GL_COLOR_ATTACHMENT6",
                     "glDrawBuffers(state_->buffer_count, forward_buffers.data())"):
            self.assertIn(text, routing)

    def test_extent_refusal_precedes_storage_mutation_for_both_planes(self):
        condition = re.search(r"if \((already_captured &&.*?)\) \{", self.attach, re.S).group(1)
        for captured in (False, True):
            for width, height in ((0, 0), (16, 32), (32, 16), (32, 32), (33, 32)):
                self.assertEqual(cpp_expression(condition, **{
                    "already_captured": captured, "targets.extent().width": 32,
                    "targets.extent().height": 32, "extent.width": width, "extent.height": height}),
                    captured and (width != 32 or height != 32))
        refusal = block(self.attach, "if (already_captured &&")
        self.assertIn('state_->failure = "diagnostic_continuation_extent_mismatch";', refusal)
        self.assertIn("return false;", refusal)
        self.assertLess(self.attach.index("diagnostic_continuation_extent_mismatch"),
                        self.attach.index("targets.ensure("))
        self.assertLess(self.attach.index("targets.ensure("),
                        self.attach.index("targets.acquire_attachment_lease()"))

    def test_forward_fallback_keeps_metadata_and_stops_after_refusal(self):
        forward = block(self.source, "bool GBufferDiagnosticCapture::attach_forward(")
        missing = block(forward, "if (!state_->forward_targets)")
        self.assertIn("abort();", missing)
        self.assertIn("return false;", missing)
        self.assertNotIn("unsupported(", missing)
        writer = block(self.source, "void GBufferDiagnosticCapture::write_current(")
        contributor = block(writer, "const auto record_contributor = [&]")
        self.assertIn("abort();", contributor)
        self.assertIn("return;", block(contributor, "if (state_->refused)"))
        self.assertLess(contributor.index("if (state_->refused)"),
                        contributor.index("const std::string label"))
        condition = re.search(r"if \((submission.shader_variant.empty\(\).*?)\) \{",
                              contributor, re.S).group(1)
        for size in (0, 1, 1007, 1008, 1024, 1025):
            self.assertEqual(cpp_expression(condition, **{
                "submission.shader_variant.empty()": size == 0,
                "submission.shader_variant.size()": size, "suffix.size()": 17}),
                size == 0 or size > 1007)
        self.assertIn('suffix = ":contributor_only"', contributor)
        self.assertIn('"diagnostic_contributor_label_limit"', contributor)
        self.assertLess(contributor.index("1024 - suffix.size()"),
                        contributor.index("const std::string label"))
        self.assertIn("auto contributor = submission;", contributor)
        self.assertIn("contributor.shader_variant = label;", contributor)
        refused = block(contributor, "if (!state_->table.submit(contributor, id))")
        self.assertIn('"diagnostic_contributor_identity_refused"', refused)
        self.assertIn("state_->refused = true;", refused)
        self.assertNotIn("throw", contributor)
        self.assertEqual(writer.count("record_contributor();"), 2)
        detached = block(writer, "if (!state_->framebuffer)")
        self.assertIn("record_contributor();", block(detached,
                      "if (submission.pass == DiagnosticPass::Forward)"))
        self.assertLess(writer.index("write(*entry.shader, submission)"),
                        writer.rindex("record_contributor();"))


class TerrainCaptureResourceWiring(unittest.TestCase):
    """Evaluate capture resource wiring and scalar guards; no native GL execution."""

    def setUp(self):
        self.source = read(CLIENT / "rendering/TerrainCoverageCapture.cpp")
        self.capture = block(self.source, "bool RenderPipeline::capture_terrain_coverage(")
        self.adapter = read(CLIENT / "rendering/rhi/gl/CoverageCapture.cpp")
        self.sources = block(self.adapter, "bool capture_coverage_sources(")
        self.replay = block(self.adapter, "bool CaptureFog(")
        self.writer = block(self.source, "bool WriteCoveragePlane(")

    def test_manifest_retains_lighting_sources_and_uploaded_uniform_snapshots(self):
        capture = re.sub(r"\(\s+", "(", compact(self.capture))
        records = (
            'receipt["lighting_sources"] = std::move(sources);',
            'receipt["lighting_uniforms"] = Rhi::capture_coverage_uniforms('
            'ProgramOf(m_lighting_pass ? m_lighting_pass->shader().get() : nullptr));',
            'const auto aerial = ProgramOf(m_aerial_pass ? m_aerial_pass->shader().get() : nullptr);',
            'receipt["fog_uniforms"] = Rhi::capture_coverage_uniforms(aerial);',
        )
        for record in records:
            with self.subTest(record=record):
                self.assertIn(record, capture)
                self.assertLess(capture.index(record), capture.index('receipt["complete"] = true'))
        uniforms = block(self.adapter, "Json capture_coverage_uniforms(")
        for readback in ("glGetActiveUniform(", "glGetUniformfv(", "glGetUniformiv("):
            self.assertIn(readback, uniforms)
        refusal = block(self.capture, 'if (receipt["lighting_uniforms"].contains("status")')
        self.assertIn('receipt["fog_uniforms"].contains("status")', capture)
        self.assertEqual(compact(refusal), "return false;")

    def test_allocated_frame_owners_supply_nonzero_recorded_source_handles(self):
        # Lighting builds only its own inputs. Capture must fill these from the
        # same owners used by the production scene and aerial consumers.
        owners = {
            "sky_view": ('m_render_registry.texture("sky_view_lut")', 13),
            "transmittance": ('m_render_registry.texture("transmittance_lut")', 14),
        }
        self.assertIn("auto context = m_frame_lighting_ctx;", self.capture)
        assignments = dict(re.findall(r"context\.(\w+) = (.*?);", compact(self.capture)))
        for field, (expression, handle) in owners.items():
            with self.subTest(field=field):
                self.assertEqual(assignments.get(field), expression)
                self.assertLess(self.capture.index(f"context.{field} ="),
                                self.capture.index("Rhi::capture_coverage_sources("))
                self.assertGreater(cpp_expression(assignments[field], **{expression: handle}), 0)
        self.assertIn("const auto& scene = context.fullscreen.scene;", self.sources)
        for name, field in (("lit-scene", "scene.color"), ("opaque-scene", "scene.opaque"),
                            ("sky-view", "context.sky_view"), ("transmittance", "context.transmittance")):
            self.assertIn(f'"{name}", Resources::name(resources, {field})', compact(self.sources))
        texture = block(self.adapter, "bool CaptureTexture(")
        self.assertIn("!write({name, texture, extent,", compact(texture))
        self.assertIn("WriteCoveragePlane(out_dir, plane, sources)", self.capture)
        self.assertIn('{"texture", plane.texture}', self.writer)
        self.assertIn('{"status", "captured"}', self.writer)
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        lighting = block(pipeline, "RenderContext RenderPipeline::make_lighting_context(")
        self.assertIn("m_scene.populate_fullscreen(ctx)", lighting)
        for field in owners:
            self.assertNotIn(f"ctx.{field} =", lighting)
        self.assertIn("m_frame_lighting_ctx = make_lighting_context(camera);", pipeline)

    def has_storage(self, texture, allocated=True, width=8, height=8, depth=1, error=0):
        helper = block(self.adapter, "bool HasTextureStorage(")
        guard = re.search(r"if \((.*?)\) \{", compact(helper)).group(1)
        self.assertIn("return false;", block(helper, "if ("))
        if cpp_expression(guard, texture=texture, **{
                "glIsTexture(texture)": int(allocated), "GL_TRUE": 1}):
            return False
        for dimension in ("WIDTH", "HEIGHT", "DEPTH"):
            self.assertIn(f"glGetTextureLevelParameteriv(texture, 0, GL_TEXTURE_{dimension},", helper)
        result = re.search(r"return (.*?);", helper[helper.index("GLint width"):], re.S).group(1)
        return cpp_expression(result, width=width, height=height, depth=depth,
                              **{"glGetError()": error, "GL_NO_ERROR": 0})

    def test_replay_refuses_each_missing_or_unallocated_input_before_draw_and_completion(self):
        inputs = re.search(r"const std::array<GLuint, 3> inputs\{(.*?)\};",
                           self.replay, re.S).group(1)
        self.assertEqual(compact(inputs), "Resources::name(context.registry, context.fullscreen.sampled_depth), "
                         "Resources::name(context.registry, context.sky_view), "
                         "Resources::name(context.registry, context.transmittance)")
        loop = block(self.replay, "for (const auto input : inputs)")
        self.assertEqual(compact(loop), "if (!HasTextureStorage(input)) { return false; }")
        self.assertLess(self.replay.index("for (const auto input : inputs)"),
                        self.replay.index("FogReadback restore;"))
        self.assertLess(self.replay.index("FogReadback restore;"),
                        self.replay.index("AttributedGl::Submit("))
        capture = compact(self.capture)
        self.assertIn("if (aerial_available && !m_sky_lut.ready()) return false;", capture)
        self.assertLess(capture.index("!m_sky_lut.ready()"), capture.index("Rhi::capture_coverage_sources("))
        self.assertIn("if (program && !CaptureFog(write, program, context, froxel)) return false;",
                      compact(self.sources))
        self.assertLess(capture.index("if (!Rhi::capture_coverage_sources("),
                        capture.index('receipt["complete"] = true'))
        available = re.search(r"const bool aerial_available =\s*(.*?);", self.capture, re.S).group(1)
        self.assertNotIn("m_sky_lut.ready()", available)
        # Each required slot: zero name, generated/deleted name, or empty storage.
        for slot in range(3):
            for invalid in ({"texture": 0}, {"texture": 9, "allocated": False},
                            {"texture": 9, "width": 0}, {"texture": 9, "height": 0},
                            {"texture": 9, "depth": 0}, {"texture": 9, "error": 1282}):
                with self.subTest(slot=slot, invalid=invalid):
                    handles = [self.has_storage(11), self.has_storage(13), self.has_storage(14)]
                    handles[slot] = self.has_storage(**invalid)
                    self.assertFalse(all(handles))
        self.assertTrue(all(self.has_storage(handle) for handle in (11, 13, 14)))

    def test_volume_is_required_only_when_uploaded_shader_mode_samples_it(self):
        self.assertIn('glGetUniformLocation(program, "u_volumetricMode")', self.replay)
        self.assertIn("glGetUniformiv(program, location, &volumetric_mode);", self.replay)
        guard = re.search(r"if \((glGetError\(\).*?)\) \{", compact(self.replay)).group(1)
        self.assertEqual(compact(block(self.replay, "if (glGetError()")), "return false;")
        self.assertLess(self.replay.index(guard), self.replay.index("FogReadback restore;"))
        for mode in (0, 1, -1):
            for stored in (False, True):
                for error in (0, 1282):
                    with self.subTest(mode=mode, stored=stored, error=error):
                        self.assertEqual(cpp_expression(guard, volumetric_mode=mode, **{
                            "glGetError()": error, "GL_NO_ERROR": 0,
                            "HasTextureStorage(froxel)": stored}),
                            error != 0 or (mode != 0 and not stored))

    def test_missing_or_unallocated_quad_refuses_before_replay(self):
        self.assertIn("const auto quad = Resources::name(context.registry, context.fullscreen.quad)", self.replay)
        guard = re.search(r"if \((!quad.*?)\) \{", compact(self.replay)).group(1)
        self.assertEqual(compact(block(self.replay, "if (!quad")), "return false;")
        self.assertLess(self.replay.index(guard), self.replay.index("FogReadback restore;"))
        for handle, allocated in ((0, False), (0, True), (7, False), (7, True)):
            with self.subTest(handle=handle, allocated=allocated):
                self.assertEqual(cpp_expression(guard, **{
                    "quad": handle,
                    "glIsVertexArray(quad)": int(allocated), "GL_TRUE": 1}),
                    handle == 0 or not allocated)
        available = re.search(r"const bool aerial_available =\s*(.*?);", self.capture, re.S).group(1)
        self.assertNotIn("fullscreen.quad", available)

    def test_optional_absence_stays_unavailable(self):
        texture = block(self.adapter, "bool CaptureTexture(")
        self.assertEqual(compact(block(texture, "if (texture == 0)")), "return write({name});")
        absent = compact(block(self.writer, "if (!plane.texture)"))
        self.assertEqual(absent, 'source = {{"status", "unavailable"}}; return true;')
        self.assertLess(texture.index("if (texture == 0)"), texture.index("glGetTextureLevelParameteriv("))
        self.assertIn("aerial_available ? aerial : Rhi::ProgramHandle{}", self.capture)
        self.assertIn('if (!aerial_available) sources["aerial"] = {{"status", "unavailable"}};',
                      compact(self.capture))
        available = re.search(r"const bool aerial_available =\s*(.*?);", self.capture, re.S).group(1)
        for mask in range(16):
            flags = [bool(mask & (1 << bit)) for bit in range(4)]
            with self.subTest(flags=flags):
                self.assertEqual(cpp_expression(available, **{
                    "m_aerial_pass": flags[0], "m_aerial_pass->shader()": flags[1],
                    "m_aerial_pass->shader()->IsValid()": flags[2],
                    "m_isolation_config.renders(Client::ScenarioHarness::IsolationLayer::Aerial)": flags[3]}),
                    all(flags))

    def test_volume_readbacks_follow_texture_update_barrier_after_image_store(self):
        froxel = read(CLIENT / "rendering/passes/FroxelPass.cpp")
        integrate = block(froxel, "void FroxelPass::execute_integrate(")
        self.assertIn("m_integrated_tex.handle(), 0, Rhi::NextUse::Sample", integrate)
        self.assertIn(".dispatch(", integrate)
        self.assertIn(".preserve_for_replay = true", integrate)
        adapter = compact(read(CLIENT / "rendering/rhi/gl/Compute.cpp"))
        self.assertIn("if (uses(view.after, NextUse::Sample)) out.barriers |= GL_TEXTURE_FETCH_BARRIER_BIT;", adapter)
        self.assertIn("m_froxel_pass->integrated_texture()", self.capture)
        self.assertIn("Gl::copy_image_name(integrated, ViewDimension::Volume3D, ImageFormat::Rgba16Float)",
                      compact(self.sources))
        self.assertIn("if (integrated && !froxel) return false;", compact(self.sources))
        copy = block(read(CLIENT / "rendering/rhi/gl/Compute.cpp"), "u32 Gl::copy_image_name(")
        self.assertLess(copy.index("images().find(handle)"), copy.index("glMemoryBarrier("))
        self.assertLess(copy.index("glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT)"),
                        copy.index("return slot->object;"))
        barrier = self.sources.index("Gl::copy_image_name(")
        for name in ("fog-inscatter", "fog-transmittance"):
            self.assertLess(barrier, self.sources.index(f'"{name}"'))
        self.assertLess(barrier, self.sources.index("CaptureFog("))
        # The capture hook is after the finished render, before presentation.
        hook = block(read(CLIENT / "core/ScenarioRunnerCapture.cpp"),
                     "void ScenarioRunnerImpl::onPreRenderWorldSweep()")
        self.assertLess(hook.index("renderPipeline.render_frame("), hook.index("capture_terrain_coverage("))


class DiagnosticFixtureLifetimeWiring(unittest.TestCase):
    """Keep test-body borrows out of the longer-lived GL fixture input."""

    def assert_local_borrow(self, suite, name, owners, bindings):
        source = read(ROOT / "test/rendering/diagnostic_attribution_test.cpp")
        body = block(source, f"TEST_F({suite}, {name})")
        local_input = "auto input = input_;"
        self.assertIn(local_input, body)
        # The fixture input may only be read to initialize the local copy.
        self.assertEqual(len(re.findall(r"\binput_\b", body)), 1)
        for owner in owners:
            self.assertLess(body.index(owner), body.index(local_input))
        for binding in bindings:
            self.assertLess(body.index(local_input), body.index(binding))
            self.assertLess(body.index(binding), body.index("pass_.execute("))
        self.assertIn("pass_.execute(ctx_, entities_, input)", body)

    def test_authored_view_borrows_end_before_the_local_view(self):
        for name in ("AuthoredIdentityBoundsPreserveDrawsAndRefuseOnlyCapture",
                     "AuthoredUpgradeRestoresLiveCallerFramebuffers"):
            with self.subTest(name=name):
                self.assert_local_borrow(
                    "DiagnosticAttributionGl", name,
                    ("const auto view = RenderView::Validate(description);",),
                    ("input.authored_view = &view;",))

    def test_resident_terrain_borrow_ends_before_local_support(self):
        self.assert_local_borrow(
            "UnavailableImpostorGl", "UnavailableProducerProgramFailsAnAttachedCapture",
            ("SubmittedLiveTerrain support;",), ("input.resident_live_terrain = &support;",))

    def test_ladder_callbacks_end_before_local_observations(self):
        self.assert_local_borrow(
            "DiagnosticAttributionGl", "LadderFarDrawsDoNotInheritTheLastLiveTerrainIdentity",
            ("const auto current_identity =", "DiagnosticId live{};",
             "std::vector<DiagnosticId> ladder_ids;"),
            ("input.submit_terrain_chunks = [&]", "input.submit_ladder = [&]"))


class DiagnosticCaptureRefusalWiring(unittest.TestCase):
    """Guard capture-only refusals without executing native code or GL."""

    def test_authored_hex_key_budget_includes_the_entire_prefix(self):
        render = block(read(CLIENT / "rendering/passes/StaticDrawPass.cpp"),
                       "StaticDrawStats StaticDrawPass::Render(")
        prefix = re.search(
            r'(?:constexpr std::string_view mesh_prefix|std::string mesh_key) = "([^"]+)";',
            render).group(1)
        condition = re.search(r"if \((identity.empty\(\).*?)\) \{", render).group(1)
        for length in (0, 1, 506, 507, 508, 509, 1023, 1024, 1025, 507, 508, 1):
            with self.subTest(length=length):
                refused = bool(cpp_expression(condition, **{
                    "identity.empty()": length == 0, "identity.size()": length,
                    "mesh_prefix.size()": len(prefix)}))
                encoded = prefix + (b"x" * length).hex()
                self.assertEqual(refused, length == 0 or len(encoded) > 1024)
                if not refused:
                    self.assertLessEqual(len(encoded), 1024)

    def test_authored_identity_bounds_refuse_coverage_without_throwing(self):
        source = read(CLIENT / "rendering/passes/StaticDrawPass.cpp")
        render = block(source, "StaticDrawStats StaticDrawPass::Render(")
        capture = block(render[render.index("const auto write_identity ="):], "if (capture)")
        condition = re.search(r"if \((identity.empty\(\).*?)\) \{", capture).group(1)
        refused = block(capture, "if (identity.empty()")
        self.assertIn('capture->unsupported("authored_static_surface")', refused)
        self.assertIn("capture->clear_current_identity()", refused)
        self.assertNotRegex(refused, r"\b(?:throw|return|continue)\b")
        supported = block(capture, "else")
        self.assertIn('constexpr std::string_view mesh_prefix = "authored/"', capture)
        self.assertIn("mesh_key.assign(mesh_prefix)", supported)
        self.assertIn("mesh_key.reserve(1024)", supported)
        self.assertIn("mesh_key += digits[byte >> 4]", supported)
        self.assertIn("mesh_key += digits[byte & 15]", supported)
        self.assertIn('.shader_variant = "static_asset"', supported)
        self.assertIn(".provenance = DiagnosticProvenance::Mesh", supported)
        self.assertIn(".generated_mesh = mesh_key", supported)
        self.assertNotIn("reserve(", refused)
        for length in (0, 1, 507, 508, 509, 1023, 1024, 1025):
            with self.subTest(length=length):
                actual = cpp_expression(condition, **{
                    "identity.empty()": length == 0, "identity.size()": length,
                    "mesh_prefix.size()": len("authored/")})
                self.assertEqual(actual, length == 0 or length > 507)
        self.assertIn('.shader_variant = "glass_oit"', supported)
        self.assertIn('.pass = DiagnosticPass::Forward', supported)
        self.assertIn('write_identity(draw, GBufferDiagnosticCapture::Current(), nullptr, key)', render)
        self.assertLess(render.index(capture), render.index("Rhi::StaticIdentity(write_deferred)"))
        submit = block(read(CLIENT / "rendering/rhi/gl/StaticDraw.cpp"), "void submit(")
        self.assertLess(submit.index("glBindVertexArray("), submit.index("batch.write_identity(draw)"))
        self.assertLess(submit.index("batch.write_identity(draw)"), submit.index("glDrawElements,"))
        targets = read(CLIENT / "rendering/rhi/gl/DiagnosticTargets.cpp")
        unsupported = block(targets, "void GBufferDiagnosticCapture::unsupported(")
        self.assertIn("state_->failed = true", unsupported)
        self.assertIn(".provenance = DiagnosticProvenance::Unsupported", unsupported)
        clear = block(targets, "void GBufferDiagnosticCapture::clear_current_identity()")
        self.assertIn("const DiagnosticId id{}", clear)
        self.assertIn("const auto name = Rhi::Gl::program_name(entry.shader->handle())", clear)
        bound = block(clear, "if (name == static_cast<GLuint>(program))")
        self.assertIn("glProgramUniform4uiv(name, entry.identity, 1, id.data())", bound)

    def test_ladder_submission_refusals_invalidate_after_the_whole_submission(self):
        source = read(CLIENT / "rendering/passes/GBufferPass.cpp")
        chunks = block(source, "void GBufferPass::geometry_pass_chunks(")
        guard = re.search(r"if \(([^\n]*far_stats.refused[^\n]*)\) \{", chunks)
        self.assertIsNotNone(guard, "The complete Ladder submission must check refusals")
        refusal = block(chunks, guard.group())
        self.assertIn("capture->abort()", refusal)
        self.assertLess(chunks.index("diagnostic_draw.prepare(command)"), guard.start())
        self.assertLess(chunks.index("        });"), guard.start())
        self.assertLess(guard.start(), chunks.index("stats.far_region_draws +="))
        for attached in (False, True):
            for refused in (0, 1, 2, 65536):
                with self.subTest(attached=attached, refused=refused):
                    self.assertEqual(bool(cpp_expression(guard.group(1), **{
                        "capture": attached, "far_stats.refused": refused})),
                        attached and refused != 0)
        targets = read(CLIENT / "rendering/rhi/gl/DiagnosticTargets.cpp")
        self.assertIn("state_->failed = true", block(targets, "void GBufferDiagnosticCapture::abort()"))
        self.assertIn("!state_->failed", block(targets, "bool GBufferDiagnosticCapture::complete()"))


class DiagnosticContributorWiring(unittest.TestCase):
    """Evaluate bounded admission and guard the shared deferred/contributor path."""

    def setUp(self):
        self.source = read(CLIENT / "rendering/rhi/gl/DiagnosticTargets.cpp")
        self.attach = block(self.source, "bool GBufferDiagnosticCapture::attach_target(")

    def test_selected_storage_is_ensured_and_leased_before_attachment(self):
        self.assertIn("auto& targets = forward ? *state_->forward_targets : *state_->targets",
                      self.attach)
        ensure = self.attach.index("targets.ensure(true, extent, 7)")
        lease = self.attach.index("state_->attachment_lease = targets.acquire_attachment_lease()")
        self.assertLess(ensure, lease)
        self.assertLess(lease, self.attach.index("glFramebufferTexture2D("))
        forward = block(self.source, "bool GBufferDiagnosticCapture::attach_forward(")
        self.assertLess(forward.index("if (!state_->forward_targets)"),
                        forward.index("attach_target(framebuffer, color_texture, false, extent, true)"))
        constructor = block(self.source,
                            "GBufferDiagnosticCapture::GBufferDiagnosticCapture(DiagnosticTargets&")
        self.assertLess(constructor.index("forward_targets == &targets"),
                        constructor.index("SetCurrent(this)"))
        self.assertIn("throw std::invalid_argument", block(constructor,
                      "if (forward_targets == &targets)"))
        forward_buffers = block(self.attach, "if (forward || already_captured)")
        self.assertIn("auto forward_buffers = state_->buffers", forward_buffers)
        self.assertIn("forward_buffers[6] = GL_COLOR_ATTACHMENT6", forward_buffers)
        self.assertIn("glDrawBuffers(state_->buffer_count, forward_buffers.data())", forward_buffers)
        self.assertEqual(self.attach.count("state_->attachment_lease.texture()"), 2)

    def test_attachment_order_allows_continuations_and_refuses_nested_or_early_forward_calls(self):
        condition = re.search(r"if \((.*?)\) \{", self.attach, re.S).group(1)
        match = re.fullmatch(r"(.*?)\(forward \? (.*?) : (.*?)\)", condition, re.S)
        self.assertIsNotNone(match)
        for attached in (False, True):
            for captured in (False, True):
                for forward_captured in (False, True):
                    for forward in (False, True):
                        selected = match.group(2 if forward else 3)
                        actual = cpp_expression(match.group(1) + "(" + selected + ")", **{
                            "state_->framebuffer": int(attached), "state_->captured": captured,
                            "state_->forward_captured": forward_captured})
                        expected = attached or (not captured if forward else forward_captured)
                        self.assertEqual(actual, expected)
        self.assertIn("state_->forward_captured = true", self.attach)

    def test_forward_and_deferred_writers_gate_submission_and_clear_rejected_ids(self):
        writer = block(self.source, "void GBufferDiagnosticCapture::write(")
        self.assertIn("submission.pass == (state_->forward ? DiagnosticPass::Forward : DiagnosticPass::GBuffer)",
                      compact(writer))
        mismatch = block(writer, "if (!matching_pass)")
        self.assertIn('unsupported("diagnostic_contributor_pass_mismatch",', mismatch)
        self.assertNotIn("return;", mismatch)
        self.assertIn("matching_pass && !state_->refused && !state_->table.submit(submission, id)",
                      writer)
        self.assertLess(writer.index("DiagnosticId id{}"), writer.index("glProgramUniform4uiv("))
        self.assertIn("id.data()", writer)
        current = block(self.source, "void GBufferDiagnosticCapture::write_current(")
        self.assertIn("return;", block(current, "if (!state_->framebuffer)"))
        self.assertIn("glGetIntegerv(GL_CURRENT_PROGRAM, &program)", current)
        self.assertIn("Rhi::Gl::program_name(entry.shader->handle()) == static_cast<GLuint>(program)",
                      current)
        self.assertIn("write(*entry.shader, submission)", current)
        self.assertIn('"diagnostic_writer_without_variant"', current)

    def test_feedback_bounds_precede_comparison_and_compilation(self):
        variant = block(self.source, "Shader* GBufferDiagnosticCapture::variant(")
        count = re.search(r"if \((feedback_varyings.size\(\) > \d+) \|\|", variant).group(1)
        name = re.search(r"return (name.size\(\) > \d+);", variant).group(1)
        for size in (0, 1, 3, 4, 65536):
            self.assertEqual(cpp_expression(count, **{"feedback_varyings.size()": size}), size > 3)
        for size in (0, 1, 63, 64, 65, 1024):
            self.assertEqual(cpp_expression(name, **{"name.size()": size}), size > 64)
        cache = variant.index("for (const auto& entry")
        self.assertLess(variant.index(count), cache)
        self.assertLess(cache, variant.index("if (state_->variants.size() >= kMaxVariants)"))
        self.assertLess(variant.index(count), variant.index("std::make_unique<Shader>"))
        self.assertIn("entry.feedback_varyings == feedback_varyings", variant)
        self.assertIn("shader->FragmentPath().c_str(), feedback_varyings, defines", variant)

    def test_variant_and_detachment_failures_record_the_active_pass(self):
        variant = block(self.source, "Shader* GBufferDiagnosticCapture::variant(")
        for marker in ("if (!shader || !shader->IsValid())",
                       "if (state_->variants.size() >= kMaxVariants)",
                       "if (!program || (!zero_ids && identity < 0))"):
            self.assertIn("state_->forward ? DiagnosticPass::Forward : DiagnosticPass::GBuffer",
                          block(variant, marker))
        detach = block(self.source, "void GBufferDiagnosticCapture::detach()")
        self.assertIn("state_->forward ? DiagnosticPass::Forward : DiagnosticPass::GBuffer",
                      block(detach, "if (!state_->failure.empty())"))

    def test_generated_key_bounds_and_namespaces_precede_registry_mutation(self):
        table = read(CLIENT / "rendering/DiagnosticDrawTable.h")
        submit = block(table, "bool submit(")
        length = re.search(r"submission.generated_mesh.size\(\) > \d+", submit).group()
        for size in (0, 1, 1023, 1024, 1025, 65536):
            self.assertEqual(cpp_expression(length, **{"submission.generated_mesh.size()": size}),
                             size > 1024)
        for text in ("!submission.mesh_path.empty() || !valid_path(submission.generated_mesh)",
                     "submission.mesh_path.empty() && submission.generated_mesh.empty()",
                     'submission.generated_mesh.empty() ? ":asset:" : ":generated:"',
                     'mesh["generated"] = submission.generated_mesh'):
            self.assertIn(text, submit)
        for check in (length, "mesh_json = mesh.dump()", "added > max_json_bytes - json_bytes_"):
            self.assertLess(submit.index(check), submit.index("mesh_ids_.emplace("))


class DiagnosticSnapshotStageWiring(unittest.TestCase):
    def test_plant_submission_has_an_explicit_foliage_identity_mapping(self):
        plant = block(read(CLIENT / "rendering/passes/PlantProcgenPass.cpp"),
                      "void PlantProcgenPass::execute(")
        variants = re.findall(r'\.shader_variant = "([^"]+)"', plant)
        self.assertEqual(variants, ["plant_procgen"])
        producer = block(read(CLIENT / "rendering/passes/DebugViewPass.h"),
                         "static ProducerKind producer(")
        self.assertIn("return ProducerKind::Unsupported;", block(producer, "if (!supported)"))
        foliage = re.search(r'if \(([^{}]+)\)\s*\{\s*return ProducerKind::Foliage;', producer)
        self.assertIsNotNone(foliage)
        spellings = re.findall(r'variant == "([^"]+)"', foliage.group(1))
        self.assertIn(variants[0], spellings)
        for unknown in ("", "plant_procgen_ladder", "plant_procgen_unknown"):
            with self.subTest(variant=unknown):
                self.assertNotIn(unknown, spellings)

    def test_snapshot_finishes_after_decal_submission_before_lighting_and_post(self):
        source = read(CLIENT / "rendering/RenderPipeline.cpp")
        dispatch = block(source, "void RenderPipeline::dispatch_stages(")
        finish = block(dispatch, 'if (diagnostic_frame && node == "ground_decals")')
        self.assertIn("DebugViewPass::end_frame(diagnostic_frame, make_debug_view_context(camera));",
                      finish)
        self.assertLess(dispatch.index("(this->*fn)(camera);"), dispatch.index(finish))
        stages = block(source, "RenderPipeline::stage_executor_table() {")
        names = re.findall(r'\{"([a-z_]+)", &RenderPipeline::execute_stage_', stages)
        self.assertEqual(names[:7], ["shadow", "gbuffer", "plant_procgen", "ground_decals",
                                     "ssao", "ssao_blur", "lighting"])
        self.assertEqual(dispatch.count("DebugViewPass::end_frame("), 1)
        self.assertIn("auto diagnostic_frame = m_debug_view_pass && (", dispatch)
        self.assertIn("DebugViewPass::controls().enabled)", dispatch)

    def test_snapshot_owns_distinct_lazy_contributor_storage_and_resets_both_planes(self):
        source = read(CLIENT / "rendering/rhi/gl/DebugView.cpp")
        snapshot = block(source, "struct DebugView::Snapshot")
        self.assertIn("DiagnosticTargets targets;", snapshot)
        self.assertIn("DiagnosticTargets contributors;", snapshot)
        frame = compact(block(source, "class DebugView::Frame"))
        self.assertRegex(frame, r"std::make_unique<GBufferDiagnosticCapture>\(\s*"
                         r"pass\.m_snapshot->targets, pass\.m_snapshot->draws, "
                         r"&pass\.m_snapshot->contributors\)")
        begin = block(source, "DebugView::begin_frame(")
        reset = "if (!m_snapshot->targets.reset() || !m_snapshot->contributors.reset())"
        self.assertIn('control.status = control.result = "Identity attachment still leased";',
                      block(begin, reset))
        self.assertLess(begin.index(reset), begin.index("m_snapshot->draws.clear();"))
        self.assertLess(begin.index("if (!control.enabled || ctx.frozen_replay)"),
                        begin.index("std::make_unique<Snapshot>()"))
        self.assertLess(begin.index("if (!control.refresh) {"),
                        begin.index("std::make_unique<Snapshot>()"))


class DiagnosticScenarioCaptureWiring(unittest.TestCase):
    def test_first_refusal_stops_sibling_writers_and_preserves_the_reason(self):
        capture = read(CLIENT / "core/ScenarioRunnerCapture.cpp")
        refuse = block(capture, "bool ScenarioRunnerImpl::refuseScenarioCapture(")
        self.assertIn("if (!scenario_failed)", refuse)
        latch = block(refuse, "if (!scenario_failed)")
        self.assertIn('scenario_failure_reason = "capture_diagnostics_" + std::string(reason);', latch)
        self.assertEqual(refuse.count("scenario_failure_reason ="), 1)
        ready = block(capture, "bool ScenarioRunnerImpl::scenarioCaptureReady(")
        self.assertIn("if (scenario_failed) { return false; }", compact(ready))
        self.assertLess(ready.index("if (scenario_failed)"),
                        ready.index("renderPipeline.diagnostic_capture_ready()"))

    def test_mutating_readiness_precedes_frame_and_recorder_updates(self):
        capture = read(CLIENT / "core/ScenarioRunnerCapture.cpp")
        ready = block(capture, "bool ScenarioRunnerImpl::scenarioCaptureReady(")
        self.assertIn("if (!renderPipeline.diagnostic_capture_ready())", ready)
        refusal = block(ready, "if (!renderPipeline.diagnostic_capture_ready())")
        self.assertIn("return refuseScenarioCapture(renderPipeline.diagnostic_capture_refusal());", refusal)
        post = block(capture, "void ScenarioRunnerImpl::onPostRenderCapture(")
        preflight = block(post, "if (renderPipeline.capture_diagnostics_enabled())")
        self.assertIn("if (!scenarioCaptureReady(width, height)) { return; }", compact(preflight))
        for update in ("++scenario_frame_count", "lod_ground_frame_recorder.record_frame(",
                       "lod_boundary_transition_recorder.record_frame(", "runtime_state_recorder.capture("):
            self.assertLess(post.index(preflight), post.index(update))

    def test_backbuffer_completion_uses_the_checked_pixel_writer(self):
        harness = read(CLIENT / "core/RuntimeScenarioHarness.cpp")
        writer = block(harness, "bool WriteBackbufferPpm(")
        self.assertIn("if (!WritePixelBufferPpm(path, width, height, pixels)) {", writer)
        self.assertIn("return false;", block(writer, "if (!WritePixelBufferPpm("))
        self.assertNotIn("std::ofstream", writer)
        self.assertLess(writer.index("!Rendering::Rhi::read_backbuffer_rgb8("),
                        writer.index("if (!WritePixelBufferPpm("))
        adapter = block(read(CLIENT / "rendering/rhi/gl/ReadPixels.cpp"),
                        "bool read_backbuffer_rgb8(")
        self.assertLess(adapter.index("CapturePixelBytes(width, height, 3, bytes)"),
                        adapter.index("destination.resize(bytes)"))
        self.assertIn("return read_pixels(WindowBackBuffer{extent}, {0, 0, extent}, "
                      "PixelFormat::RGB8, destination);", compact(adapter))
        pixels = read(CLIENT / "rendering/PixelIo.cpp")
        checked = block(pixels, "bool WritePixelBufferPpm(")
        self.assertIn("const bool written = WritePixelBufferPpmStream(output, width, height, pixels);", checked)
        self.assertIn("const bool closed = CloseCaptureFile(output);", checked)
        self.assertIn("if (!written || !closed) {", checked)

    def test_scan_and_benchmark_conflict_without_a_scenario_before_paths(self):
        config = block(read(CLIENT / "core/RuntimeScenarioConfig.cpp"),
                       "RuntimePathOptions ParseRuntimePathOptions(")
        admission = block(config, "if (diagnostics.enabled && !temporal_audit)")
        self.assertIn('const bool frame_scan = HasCommandLineOption(argc, argv, "--frame-scan");', admission)
        self.assertIn('const bool render_benchmark = HasCommandLineOption(argc, argv, "--render-benchmark");', admission)
        self.assertIn('if ((!scenario.empty() && (frame_scan || render_benchmark)) || '
                      '(frame_scan && render_benchmark)) { throw std::invalid_argument('
                      '"capture diagnostics refuse multiple capture drivers"); }', compact(admission))
        self.assertLess(config.index(admission), config.index("Persistence::PublicationFilesystem::create_directories("))

    def test_every_scenario_writer_uses_the_completed_frame_adapter(self):
        capture = read(CLIENT / "core/ScenarioRunnerCapture.cpp")
        families = (("captureWindowModeStress", 1), ("captureLodSeamArrival", 1),
                    ("captureLodGround", 1), ("captureWaterVisual", 2),
                    ("captureMaterialVisual", 2), ("captureSkyboxVisual", 1),
                    ("captureWeatherVisual", 2), ("captureLightningStrike", 2),
                    ("captureCloudShadow", 2), ("captureParticleDeterminism", 1),
                    ("captureAtmosMotion", 1), ("captureFoliageVisual", 1),
                    ("capturePrecipitation", 2), ("captureTimeOfDaySweep", 2),
                    ("capturePlayerView", 1), ("captureFarLodHorizon", 1),
                    ("captureSkinnedMeshVisual", 1), ("captureShowcaseVideo", 1),
                    ("captureCreatureSlice", 1))
        for family, count in families:
            with self.subTest(family=family):
                body = block(capture, "void ScenarioRunnerImpl::" + family + "(")
                self.assertNotIn("WritePixelBufferPpm(", body)
                self.assertNotIn("WriteBackbufferPpm(", body)
                self.assertEqual(len(re.findall(r"writeScenario(?:Pixels|Backbuffer)\(", body)), count)
        post = block(capture, "void ScenarioRunnerImpl::onPostRenderCapture(")
        self.assertIn("RenderPipeline::CaptureCleanup diagnostic_cleanup(renderPipeline);", post)
        self.assertLess(post.index("scenarioCaptureReady(width, height)"),
                        post.index("++scenario_frame_count"))
        self.assertLess(post.index("renderPipeline.capture_diagnostics_enabled() && scenario_failed"),
                        post.index("runtime_state_recorder.capture("))

    def test_scenario_identity_is_observed_from_the_completed_frame(self):
        capture = read(CLIENT / "core/ScenarioRunnerCapture.cpp")
        observe = block(capture, "ScenarioRunnerImpl::scenarioCaptureManifest() const")
        for observation in ("renderPipeline.diagnostic_capture_manifest()",
                            "input.simulation_tick = gameSession->GetSimulationTickCount()",
                            "input.world_seed = gameSession->GetMetadata().seed",
                            "gameSession->PresetContentHash()",
                            'input.render_settings["scenario"] = scenario_config.scenario'):
            self.assertIn(observation, observe)
        source = read(CLIENT / "rendering/RenderPipeline.cpp")
        publish = block(source, "bool RenderPipeline::capture_diagnostics(")
        self.assertNotIn("std::move(m_diagnostic_capture)", publish)
        self.assertIn("m_diagnostic_capture->finish(", publish)
        readback = read(CLIENT / "rendering/DiagnosticReadback.h")
        self.assertIn("return scope_ ? scope_->complete() : identity_complete_;", readback)

    def test_refusal_and_disabled_bypass_precede_output(self):
        pipeline = read(CLIENT / "rendering/RenderPipeline.h")
        publish = block(pipeline, "bool with_diagnostic_capture(")
        self.assertLess(publish.index("diagnostic_capture_refusal().empty() &&"),
                        publish.index("WithCaptureManifest(path, observe(), write_capture)"))
        self.assertIn("if (!m_capture_diagnostics.enabled) { return write_capture(); }", compact(publish))
        runner = read(CLIENT / "core/ScenarioRunnerImpl.h")
        write = block(runner, "bool writeScenarioCapture(")
        self.assertLess(write.index("scenarioCaptureReady(width, height)"),
                        write.index("renderPipeline.with_diagnostic_capture("))
        capture = read(CLIENT / "core/ScenarioRunnerCapture.cpp")
        ready = block(capture, "bool ScenarioRunnerImpl::scenarioCaptureReady(")
        self.assertIn("capture_extent_mismatch", ready)
        self.assertIn("width <= 0 || height <= 0", ready)
        self.assertLess(ready.index("diagnostic_capture_refusal()"),
                        ready.index("return true;", ready.index("capture_extent_mismatch")))
        pixels = block(capture, "bool ScenarioRunnerImpl::writeScenarioPixels(")
        self.assertLess(pixels.index("CapturePixelBytes(width, height, 3, bytes)"),
                        pixels.index("return writeScenarioCapture("))

    def test_admission_covers_all_supported_and_unsupported_producers_before_paths(self):
        config = block(read(CLIENT / "core/RuntimeScenarioConfig.cpp"),
                       "RuntimePathOptions ParseRuntimePathOptions(")
        admission = block(config, "if (diagnostics.enabled && !temporal_audit)")
        supported = set(re.findall(r"scenario == ScenarioName::(\w+)", admission))
        self.assertEqual(supported, {"world_visual_sweep",
                                     "lod_seam_arrival_smoke", "lod_ground_smoke", "skybox_visual_smoke",
                                     "cloud_shadow_smoke", "timeofday_sweep_smoke", "player_view_smoke",
                                     "skinned_mesh_visual_smoke", "creature_slice_smoke"})
        unsupported = admission[admission.index("for (const auto unsupported :"):]
        unsupported = unsupported[:unsupported.index("})")]
        self.assertEqual(set(re.findall(r"ScenarioName::(\w+)", unsupported)),
                         {"window_mode_stress_smoke", "material_visual_smoke", "farlod_horizon_smoke", "water_visual_smoke",
                          "weather_visual_smoke", "particle_emitter_determinism_smoke",
                          "foliage_visual_smoke", "precipitation_smoke"})
        for producer in ("--render-parity-ssao", "--bake-tree-impostor", "--survey",
                         "--ui-screenshot", "--ui-thumbs", "--scene-config",
                         "--timelapse", "--timelapse-frames"):
            self.assertIn('"' + producer + '"', admission)
        self.assertIn("HasCommandLineOption(argc, argv, producer)", admission)
        self.assertIn("capture diagnostics refuse multiple capture drivers", admission)
        self.assertLess(config.index("if (diagnostics.enabled && !temporal_audit)"),
                        config.index("options.diagnostics = diagnostics;"))
        self.assertLess(config.index("options.diagnostics = diagnostics;"),
                        config.index("for (const auto& [flag, path, absolute] :"))


class PassCallerStateContract(unittest.TestCase):
    """Shipping preservation uses known values; external callers query explicitly."""

    def test_ordinary_passes_have_zero_shipping_preservation_enable_queries(self):
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        cases = (("Lighting", "lighting", ".depth_test_enabled = true",
                  "m_lighting_pass->execute(m_frame_lighting_ctx, caller, sky_replaces_color)"),
                 ("Skybox", "skybox", ".cull_enabled = true",
                  "m_skybox_pass->execute(skybox_ctx, camera, false,"),
                 ("Foliage", "foliage", ".cull_enabled = GL_TRUE",
                  "m_foliage_pass->execute(foliage_ctx, camera, caller)"),
                 ("GBuffer", "gbuffer", ".cull_enabled = GL_TRUE",
                  "m_gbuffer_pass->execute(gbuffer_ctx, registry, gbuffer_input, caller)"),
                 ("Particle", "particles", ".cull_enabled = GL_TRUE",
                  "m_particle_pass->execute(particle_ctx, camera, caller)"))
        for name, stage_name, value, call in cases:
            with self.subTest(pass_name=name):
                source = read(CLIENT / f"rendering/passes/{name}Pass.cpp")
                execute = block(source, f"{name}Pass::execute(")
                self.assertNotRegex(execute, r"\bglIsEnabled\w*\s*\(")
                ordinary = execute
                if name == "GBuffer":
                    ordinary = ordinary.replace(block(execute, "if (diagnostic_capture)"), "")
                    static = block(source, "void GBufferPass::geometry_pass_static_meshes(")
                    self.assertNotRegex(static, r"\bgl(?:Get\w*|IsEnabled\w*)\s*\(")
                    self.assertIn("const bool cull_was_enabled = caller.cull_enabled", static)
                    for stats in ("stats", "replay_stats"):
                        self.assertIn(f"geometry_pass_static_meshes(ctx,input,stage,registry,camera,fp,{stats},caller)",
                                      re.sub(r"\s+", "", execute))
                elif name == "Particle":
                    adapter = read(CLIENT / "rendering/rhi/gl/ParticleDraw.cpp")
                    self.assertNotIn("glIsEnabled(", block(adapter, "bool Gl::draw_particles("))
                self.assertNotRegex(ordinary, r"\bgl(?:Get\w*|IsEnabled\w*)\s*\(")
                self.assertNotIn("QueryExternal(", execute)
                self.assertIn("caller.", execute)
                stage = compact(block(pipeline, f"void RenderPipeline::execute_stage_{stage_name}("))
                self.assertIn(value, stage)
                self.assertEqual(stage.count(call), 1)
                if name == "Skybox":
                    self.assertEqual(stage.count(
                        "m_skybox_pass->execute_dome(skybox_ctx, camera, {.cull_enabled = true,"), 1)
                self.assertNotIn("execute_external(", stage)
                external = compact(block(source, f"{name}Pass::execute_external("))
                self.assertIn("CallerState::QueryExternal()", external)
                query = block(source, f"{name}Pass::CallerState::QueryExternal()")
                if name in ("Lighting", "Skybox", "GBuffer", "Foliage", "Particle"):
                    method = "depth_test_enabled" if name == "Lighting" else "culling_enabled"
                    self.assertIn("Rhi::" + method + "()", query)
                    query = block(read(CLIENT / "rendering/rhi/gl/DrawResources.cpp"), "bool " + method + "()")
                self.assertEqual(query.count("glIsEnabled("), 1)
                header = read(CLIENT / f"rendering/passes/{name}Pass.h")
                self.assertIn("return execute_external(", header)

    def test_ordinary_pass_entry_state_producers_and_order_are_pinned(self):
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        dispatch = block(pipeline, "void RenderPipeline::dispatch_stages(")
        backend = read(CLIENT / "rendering/rhi/gl/FrameStages.cpp")
        begin = block(backend, "void begin_frame()")
        self.assertIn("glEnable(GL_DEPTH_TEST)", begin)
        self.assertIn("glEnable(GL_CULL_FACE)", begin)
        self.assertLess(dispatch.index("Rhi::FrameStages::begin_frame();"),
                        dispatch.index("for (const std::string& node : kSchedule)"))
        shadow = block(pipeline, "void RenderPipeline::execute_stage_shadow(")
        self.assertIn(".cull_enabled = true", shadow)
        shadow_source = read(CLIENT / "rendering/rhi/gl/ShadowDraw.cpp")
        raster = read(CLIENT / "rendering/rhi/gl/RasterState.cpp")
        self.assertIn("draw.caller.Restore()", block(shadow_source, "bool Gl::draw_shadow("))
        self.assertIn("if (cull_enabled)", block(raster, "void RasterState::Restore()"))
        for name, stage_name in (("GBuffer", "gbuffer"), ("Particle", "particles")):
            stage = compact(block(pipeline, f"void RenderPipeline::execute_stage_{stage_name}("))
            self.assertIn(f"const {name}Pass::CallerState caller{{.cull_enabled = GL_TRUE}}", stage)
            self.assertNotIn("execute_external(", stage)
        table = block(pipeline, "RenderPipeline::stage_executor_table()")
        stages = re.findall(r'\{"([a-z_]+)",', table)
        ordered = ("shadow", "gbuffer", "plant_procgen", "ground_decals", "ssao", "ssao_blur",
                   "lighting", "depth_blit_to_lighting", "skybox", "water", "waterfall",
                   "glass_oit_accum", "glass_oit_resolve", "god_rays", "foliage",
                   "weather_opaque_snapshot", "weather_overlay", "froxel_inject",
                   "froxel_integrate", "aerial", "taau_resolve", "luminance_meter", "particles")
        positions = [stages.index(stage) for stage in ordered]
        self.assertEqual(positions, sorted(positions))
        lighting = block(pipeline, "void RenderPipeline::execute_stage_lighting(")
        self.assertIn("glEnable(GL_CULL_FACE)", block(backend, "void begin_lighting()"))
        self.assertLess(lighting.index("Rhi::FrameStages::begin_lighting();"),
                        lighting.index("m_lighting_pass->execute("))
        self.assertIn("glEnable(GL_CULL_FACE)", read(CLIENT / "rendering/rhi/gl/WaterDraw.cpp"))
        glass = read(CLIENT / "rendering/rhi/gl/GlassDraw.cpp")
        self.assertIn("glEnable(GL_CULL_FACE)", block(glass, "bool Gl::draw_glass("))
        for name in ("Ssao", "Froxel"):
            source = read(CLIENT / f"rendering/passes/{name}Pass.cpp")
            self.assertNotIn("glDisable(GL_DEPTH_TEST)", source)
        # All optional stages between the final explicit cull producer and particles
        # either retain the enable or restore it on every active backend.
        for name in ("Lighting", "GodRays", "Froxel", "Aerial", "Taau", "LuminanceMeter"):
            source = read(CLIENT / f"rendering/passes/{name}Pass.cpp")
            self.assertNotRegex(source, r"gl(?:Enable|Disable)\s*\(GL_CULL_FACE\)")
        encoder = read(CLIENT / "rendering/rhi/gl/GraphicsDevice.cpp")
        dome = block(encoder, "void encode(const Draw& draw, const ResolvedDraw& r, Dome state)")
        self.assertIn("if (state.cull_enabled) glEnable(GL_CULL_FACE);", compact(dome))
        self.assertNotIn("glIsEnabled(GL_CULL_FACE)", dome)
        self.assertNotIn("glIsEnabled(GL_DEPTH_TEST)", block(encoder, "void encode(const Draw& draw, const ResolvedDraw& r, Deferred state)"))
        for name in ("Foliage", "Particle"):
            source = read(CLIENT / f"rendering/passes/{name}Pass.cpp")
            execute = block(source, f"{name}Pass::execute(")
            if name == "Foliage":
                self.assertIn(".cull_enabled = caller.cull_enabled != 0", execute)
                self.assertIn("graphics().draw_foliage(draw)", execute)
                adapter = read(CLIENT / "rendering/rhi/gl/FoliageDraw.cpp")
                draw = compact(block(adapter, "FoliageResult Gl::draw_foliage("))
                self.assertNotIn("glIsEnabled(", draw)
                disable = draw.index("if (draw.cull_enabled) glDisable(GL_CULL_FACE);")
                restore = draw.index("if (draw.cull_enabled) glEnable(GL_CULL_FACE);", disable)
                self.assertNotRegex(draw[disable:restore], r"\breturn\b")
                for command in ("glDrawArraysIndirect", "glDrawArraysInstanced",
                                "glDrawArraysInstancedBaseInstance"):
                    self.assertIn(f"AttributedGl::Submit({command},", compact(adapter))
                continue
            if name == "Particle":
                self.assertIn(".cull_enabled = caller.cull_enabled != 0", execute)
                adapter = read(CLIENT / "rendering/rhi/gl/ParticleDraw.cpp")
                self.assertIn("if (draw.cull_enabled) { glEnable(GL_CULL_FACE); }",
                              compact(block(adapter, "bool Gl::draw_particles(")))
                continue
            self.assertIn("const GLboolean cull_was_enabled = caller.cull_enabled", execute)
            self.assertIn("if (cull_was_enabled) { glEnable(GL_CULL_FACE); }", compact(execute))
        skybox = read(CLIENT / "rendering/passes/SkyboxPass.cpp")
        overlays = skybox[skybox.index("void SkyboxPass::execute_weather_overlay("):]
        self.assertNotIn("GL_CULL_FACE", overlays)
        resolve = block(glass, "bool Gl::resolve_glass(")
        self.assertNotIn("GL_CULL_FACE", resolve)
        gbuffer = read(CLIENT / "rendering/passes/GBufferPass.cpp")
        for entry in ("geometry_pass_chunks(", "geometry_pass_skinned_meshes("):
            self.assertNotIn("GL_CULL_FACE", block(gbuffer, "void GBufferPass::" + entry))
        waterfall = compact(block(read(CLIENT / "rendering/passes/WaterfallPass.cpp"),
                                  "void WaterfallPass::execute("))
        self.assertIn("const auto uniforms = sheet_uniforms(i);", waterfall)
        self.assertIn("m_visible.push_back({i, uniforms});", waterfall)
        self.assertIn("graphics().draw_waterfalls(draw)", waterfall)
        waterfall = compact(block(read(CLIENT / "rendering/rhi/gl/WaterfallDraw.cpp"),
                                  "bool Gl::draw_waterfalls("))
        self.assertIn("glUniform1f(sheet_loc[kSheetCrestY], uniforms.crest_y);", waterfall)
        self.assertNotIn("glUniform1f(sheet_loc[kSheetCrestY], s.crest.y);", waterfall)
        self.assertIn("const GLboolean cull_was = glIsEnabled(GL_CULL_FACE)", waterfall)
        self.assertIn("if (cull_was) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);", waterfall)
        water = read(CLIENT / "rendering/rhi/gl/WaterDraw.cpp")
        self.assertIn("glDisable(GL_CULL_FACE)", block(water, "void begin_water("))
        self.assertIn("glEnable(GL_CULL_FACE)", block(water, "void end_water("))
        for execute, disable, restore in (
                (block(water, "WaterResult Gl::draw_water("), "begin_water();", "end_water();"),
                (block(glass, "bool Gl::draw_glass("), "glDisable(GL_CULL_FACE)", "glEnable(GL_CULL_FACE)")):
            disabled = execute.index(disable)
            restored = execute.index(restore, disabled)
            self.assertNotRegex(execute[disabled:restored], r"\breturn\b")
        for stage in stages[stages.index("lighting"):stages.index("particles")]:
            execute = block(pipeline, f"void RenderPipeline::execute_stage_{stage}(")
            self.assertNotIn("glDisable(GL_CULL_FACE)", execute)
        terrain = block(pipeline, "void RenderPipeline::draw_chunks_mdi(")
        self.assertIn("m_mdi_stream.submit(", terrain)
        adapter = read(CLIENT / "rendering/rhi/gl/TerrainPool.cpp")
        self.assertNotIn("GL_CULL_FACE", terrain + block(adapter, "void TerrainStream::submit(")
                         + block(adapter, "void SubmitDiagnosticTerrainBucket("))
        for filename in ("FarLodSystem.cpp", "rhi/gl/FarDraw.cpp"):
            source = read(CLIENT / f"rendering/{filename}")
            self.assertNotRegex(source, r"gl(?:Enable|Disable)\s*\(GL_CULL_FACE\)")
        replay = block(pipeline, "bool RenderPipeline::render_far_world_off_pair(")
        self.assertIn("dispatch_stages(camera)", replay)

    def test_shipping_shadow_has_zero_state_queries(self):
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        shadow = read(CLIENT / "rendering/passes/ShadowPass.cpp")
        depth = read(CLIENT / "rendering/rhi/gl/RasterState.cpp")
        adapter = read(CLIENT / "rendering/rhi/gl/ShadowDraw.cpp")
        encode = block(adapter, "bool Gl::draw_shadow(")
        # Check the execution body first: the original four queries fail here.
        execute = block(shadow, "ShadowPass::execute(")
        self.assertEqual(re.findall(r"\bgl(?:Get\w*|IsEnabled\w*)\s*\(", execute), [])
        stage = block(pipeline, "void RenderPipeline::execute_stage_shadow(")
        self.assertRegex(stage, r"m_shadow_pass->execute\(shadow_ctx,\s*shadow_input,\s*caller\)")
        self.assertIn("current_device().graphics().draw_shadow(draw)", execute)
        paths = (stage, execute, encode, block(adapter, "bool Gl::draw_local_shadow("),
                 block(adapter, "void draw_depth("),
                 block(adapter, "void draw_tint("), block(adapter, "bool resolve("),
                 block(adapter, "GeometryHandle shadow_quad("),
                 block(depth, "void RasterState::Restore()"),
                 block(depth, "void DepthState::Restore()"),
                 block(depth, "void PassDepthState::Restore()"),
                 block(pipeline, "SubmitTerrainChunksFn RenderPipeline::make_terrain_submitter("),
                 block(pipeline, "void RenderPipeline::draw_chunks_mdi("),
                 block(read(CLIENT / "rendering/rhi/gl/TerrainPool.cpp"),
                       "void TerrainStream::submit("),
                 block(read(CLIENT / "rendering/rhi/gl/TerrainPool.cpp"),
                       "void TerrainStream::Storage::ensure_mdi_capacity("))
        for path in paths:
            self.assertNotRegex(path, r"\bgl(?:Get(?:Integer\w*|Boolean\w*|Float\w*|Double\w*)|IsEnabled\w*)\s*\(")
            self.assertNotIn("QueryExternal(", path)
            self.assertNotIn("execute_external(", path)
            self.assertNotIn("glPolygonOffset", path)
        self.assertIn("draw.caller.Restore()", encode)
        self.assertLess(encode.index("draw_depth("), encode.index("draw_tint("))
        local = block(adapter, "bool Gl::draw_local_shadow(")
        self.assertIn("draw.faces.caller.Restore()", local)
        # The first state change is the clip control in draw_depth, after the rollback is armed.
        self.assertIn("glClipControl(", block(adapter, "void draw_depth("))
        for entry in (encode, local):
            armed = entry.index("ReplayRollback restore_raster")
            self.assertLess(armed, entry.index("draw_depth("))
            self.assertNotRegex(entry[:armed], r"\bgl[A-Z]\w*\s*\(")

    def test_campfire_views_follow_the_sun_and_leave_its_culling_history_alone(self):
        stage = block(read(CLIENT / "rendering/RenderPipeline.cpp"),
                      "void RenderPipeline::execute_stage_shadow(")
        order = [stage.index(step) for step in (
            "m_shadow_pass->execute(", "WithoutOcclusion all_chunks(m_mdi_stream)",
            "m_local_shadow_pass.execute(")]
        self.assertEqual(order, sorted(order))
        self.assertIn("if (m_local_shadow_light >= 0)", stage)

    def test_equipment_uses_pixel_motion_and_filters_camera_draws_on_both_backends(self):
        vertex = compact(read(ROOT / "res/shaders/static_asset.vert"))
        fragment = compact(read(ROOT / "res/shaders/static_asset.frag"))
        self.assertIn("vec4 prior = u_previousModel * vec4(a_position, 1.0)", vertex)
        self.assertIn("previousWorldPosition = windSway(prior.xyz, u_previousModel[3].xz", vertex)
        self.assertIn("vec2 delta = previous.xy / previous.w - current.xy / current.w; "
                      "gMotionVector = delta * vec2(0.5, -0.5) / u_inv_screen_size;", fragment)
        for backend in ("gl", "diligent"):
            source = compact(read(CLIENT / "rendering/rhi" / backend / "StaticDraw.cpp"))
            self.assertIn("view_parameters(batch)", source)
            self.assertIn("batch.write_identity(draw)", source)
            self.assertRegex(source, r"if \((draws\[i\]|draw)\.shadow_only \|\| "
                             r"\1\.material->alpha_mode == StaticAlphaMode::Blend\) continue;")
            self.assertRegex(source, r"if \((snapshot->draws\[index\]|draw)\.shadow_only\) continue;")

    def test_tree_caster_gate_clock_and_scheduled_submission_are_wired(self):
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        settings = compact(block(pipeline, "bool RenderPipeline::apply_graphics("))
        self.assertIn("m_shadow_pass->set_tree_casters_enabled("
                      "TreeCastersForPreset(resolved.base_preset))", settings)
        stage = block(pipeline, "void RenderPipeline::execute_stage_shadow(")
        self.assertRegex(compact(stage), r"set_tree_caster_frame\( ?camera.Position, m_wall_clock_time, "
                         r"!m_gbuffer_pass->shadow_caster_positions\(\).empty\(\) \|\| "
                         r"m_gbuffer_pass->has_authored_casters\(\)\)")
        gate = compact(block(stage, "if (m_shadow_pass->tree_casters_enabled() && !m_far_world_paired &&"))
        # Authored casters upload only when GBufferPass::execute will render the authored
        # world and publish its residency: the Terrain layer.
        self.assertIn("const auto authored = m_isolation_config.renders("
                      "Client::ScenarioHarness::IsolationLayer::Terrain) ? m_authored_draws : nullptr;", gate)
        self.assertIn("if (authored && authored->equipment_count) "
                      "m_gbuffer_pass->prewarm_world_draws(m_root_path)", gate)
        self.assertIn("shadow_ctx.render_view = m_authored_view.get()", gate)
        self.assertIn("prepare_shadow_casters(shadow_ctx, *m_frame_prepared.registry, "
                      "tree_impostor_enabled(), authored, texture_pool_meter().config)", gate)
        self.assertLess(gate.index("prewarm_world_draws("), gate.index("prepare_shadow_casters("))
        self.assertLess(stage.index("prepare_shadow_casters("), stage.index("m_shadow_pass->execute("))
        gbuffer = read(CLIENT / "rendering/passes/GBufferPass.cpp")
        casters = block(gbuffer, "void GBufferPass::prepare_shadow_casters(")
        order = [casters.index(step) for step in (
            "authored->equipment_count", "m_treeCasterIndex->Visit(", "SelectStaticCasters(",
            "m_authoredCasterScratch.equipment_groups", "m_authored_pass->PrepareCasters(")]
        self.assertEqual(order, sorted(order))
        context = block(pipeline, "RenderContext RenderPipeline::make_gbuffer_context(")
        self.assertIn("ctx.time_seconds = m_wall_clock_time", context)
        constructor = block(pipeline, "RenderPipeline::RenderPipeline()")
        self.assertEqual(pipeline.count("set_tree_caster_draw("), 1)
        roster = block(pipeline, "void RenderPipeline::enumerate_shaders(")
        enabled_roster = compact(block(
            roster, "if (m_shadow_pass->tree_casters_enabled() || m_gbuffer_pass->has_held_items())"))
        self.assertIn("shadow_input.held_items = m_gbuffer_pass.get();", stage)
        self.assertIn("m_last_render_pass_stats.held_items = gstats.held_items;",
                      block(pipeline, "void RenderPipeline::execute_stage_gbuffer("))
        self.assertIn('visit("shadow_caster", m_shadow_pass->caster_shader().get());', enabled_roster)
        for binding in ("draw_shadow_casters(", "tree_caster_camera()", "tree_caster_time()",
                        "return static_model_tex(path)",
                        ".static_model_texture_array = m_scene_textures.model_albedo()"):
            self.assertIn(binding, constructor)
        shadow = read(CLIENT / "rendering/passes/ShadowPass.cpp")
        self.assertIn("m_caster_shader.reset()", block(shadow, "void ShadowPass::reset_shader()"))
        execute = compact(block(shadow, "ShadowPass::execute("))
        self.assertIn("if (m_tree_casters_enabled && !ctx.frozen_replay && "
                      "i < kTreeCasterCascades && m_tree_caster_draw && m_caster_shader && "
                      "m_caster_shader->IsValid())", execute)
        self.assertLess(execute.index("if (!render_cascade["),
                        execute.index("input.submit_terrain(cascade_planes)"))
        self.assertLess(execute.index("input.submit_terrain(cascade_planes)"),
                        execute.index("m_tree_caster_draw(*m_caster_shader, i)"))
        self.assertIn("layers[index].caster = true", execute)
        self.assertIn(".submit_caster = Rhi::ShadowSubmit(caster)", execute)
        adapter = read(CLIENT / "rendering/rhi/gl/ShadowDraw.cpp")
        depth = compact(block(adapter, "void draw_depth("))
        self.assertLess(depth.index("if (!draw.layers[index].depth)"), depth.index("draw.submit_terrain(i)"))
        self.assertLess(depth.index("draw.submit_terrain(i)"), depth.index("if (draw.layers[index].caster)"))
        cast = block(depth, "if (draw.layers[index].caster)")
        self.assertIn("draw.submit_caster(i); glCullFace(GL_FRONT);", cast)
        self.assertLess(cast.index("draw.submit_caster(i)"), cast.index("bind_program(draw.terrain)"))
        header = read(CLIENT / "rendering/passes/ShadowPass.h")
        self.assertIn("kTreeCasterCascades = 2", header)
        self.assertIn("m_tree_casters_enabled = false", header)
        self.assertIn("m_schedule.invalidate()", block(header, "void set_tree_casters_enabled("))

    def test_tree_caster_selection_and_reload_paths_share_the_contract(self):
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        reload_one = block(pipeline, "bool RenderPipeline::reload_shader(")
        self.assertIn("const bool succeeded = shader->Reload()", reload_one)
        self.assertIn("m_shadow_pass->on_shader_reload(name, succeeded)", reload_one)
        self.assertIn("reload_shader(name, shader)", read(CLIENT / "main_client.cpp"))
        self.assertIn("reload_shader(sh_name, sh)", read(CLIENT / "app/DebugOverlays.cpp"))
        header = read(CLIENT / "rendering/passes/ShadowPass.h")
        decision = block(header, "inline void InvalidateShadowScheduleAfterReload(")
        self.assertIn('succeeded && name == "shadow_caster"', decision)
        self.assertIn("schedule.invalidate()", decision)
        source = read(CLIENT / "rendering/passes/GBufferPass.cpp")
        draw = block(source, "void GBufferPass::draw_shadow_casters(")
        prepare = block(source, "void GBufferPass::prepare_shadow_casters(")
        self.assertNotIn("m_visibleGroups", draw + prepare)
        self.assertIn("m_treeCasterIndex->Visit(", prepare)
        self.assertIn("kTreeCasterCandidateBudget", prepare)
        self.assertIn("m_staticPropCache[index]", prepare)
        self.assertIn("static_prop_supported(ctx, cp)", prepare)
        for body in (draw, prepare):
            self.assertNotIn("lookup_mesh(", body)
            self.assertNotIn("request_mesh(", body)
        stage = block(pipeline, "void RenderPipeline::execute_stage_shadow(")
        self.assertLess(stage.index("prepare_shadow_casters("), stage.index("m_shadow_pass->execute("))
        # Animals use the same pass, preset gate and near cascades.
        creatures = stage.index("prepare_creature_casters(")
        self.assertLess(creatures, stage.index("m_shadow_pass->execute("))
        self.assertIn("m_shadow_pass->tree_casters_enabled()", stage[creatures:creatures + 300])
        self.assertIn("shadow_input.creature_casters = m_gbuffer_pass.get();", stage)
        self.assertIn("m_gbuffer_pass->init_skinned_mesh(m_root_path, true);",
                      block(pipeline, "bool RenderPipeline::startup("))
        native = read(ROOT / "test/rendering/pass_context_test.cpp")
        for name in ("ShadowCasterReloadInvalidatesOnlySuccessfulCasterSwaps",
                     "ShadowTreeCasterContentOrderWinsAcrossDenseForestPermutations",
                     "ShadowTreeCasterWorkCutoffAndResidentFallbacks",
                     "ShadowTreeCasterSupportAndCacheChangesApplyOutsideTheView"):
            self.assertIn(f"TEST(PassContext, {name})", native)

    def test_tree_caster_wind_matches_visible_mesh_shader(self):
        vertex = read(ROOT / "res/shaders/shadow_map.vert")
        visible = read(ROOT / "res/shaders/instanced_mesh.vert")
        self.assertEqual(compact(block(vertex, "vec3 windSway(")),
                         compact(block(visible, "vec3 windSway(")))
        caster = vertex.split("#ifdef LUMIN_SHADOW_CASTER", 1)[1].split("#else", 1)[0]
        self.assertNotIn("aOrigin", caster)
        self.assertIn("layout (location = 3) in mat4 aInstanceMatrix", caster)
        self.assertIn("windSway(undisplaced, u_time)", caster)
        for stage in (visible, caster):
            self.assertIn("layout (location = 8) in vec4 aWind", stage)
            self.assertIn("uniform bool u_hasWind", stage)
        fragment = read(ROOT / "res/shaders/shadow_map.frag")
        leaf = compact(block(fragment, "if (u_alphaTest == 2)"))
        visible_leaf = compact(block(read(ROOT / "res/shaders/g_buffer.frag"),
                                     "if (proceduralLeaf)"))
        self.assertEqual(leaf, visible_leaf.replace("fs_in.UV", "casterUV"))

    def test_tree_caster_variant_preserves_the_original_terrain_shader_sources(self):
        expected = {
            "vert": "1164ab20eb36b8cafa54d70eba427e22abc34b98e79666dc14c05aec5b1ce6fd",
            "frag": "9da3257d1f28569784be077af23f60d5655529945ee93da78dfc3e611e871091",
        }
        for stage, digest in expected.items():
            with self.subTest(stage=stage):
                source = read(ROOT / f"res/shaders/shadow_map.{stage}")
                prefix, variant = source.split("#ifdef LUMIN_SHADOW_CASTER\n", 1)
                original = prefix + variant.split("#else\n", 1)[1].rsplit("\n#endif", 1)[0]
                self.assertEqual(hashlib.sha256(original.encode()).hexdigest(), digest)

    def test_shadow_external_boundary_and_scene_values_are_explicit(self):
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        shadow = read(CLIENT / "rendering/passes/ShadowPass.cpp")
        external = block(shadow, "ShadowPass::execute_external(")
        self.assertIn("return execute(ctx, input, CallerState::QueryExternal())", external)
        self.assertNotIn("execute_external(", pipeline)
        startup = block(pipeline, "bool RenderPipeline::startup(")
        dispatch = block(pipeline, "void RenderPipeline::dispatch_stages(")
        stage = compact(block(pipeline, "void RenderPipeline::execute_stage_shadow("))
        backend = read(CLIENT / "rendering/rhi/gl/FrameStages.cpp")
        self.assertIn("Rhi::FrameStages::startup();", startup)
        self.assertIn("Rhi::FrameStages::begin_frame();", dispatch)
        for call in ("glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE)",
                     "glClearDepth(0.0)", "glDepthFunc(GL_GREATER)"):
            self.assertIn(call, block(backend, "void startup()"))
        for call in ("glEnable(GL_DEPTH_TEST)", "glDepthMask(GL_TRUE)",
                     "glEnable(GL_CULL_FACE)", "glCullFace(GL_BACK)"):
            self.assertIn(call, block(backend, "void begin_frame()"))
        self.assertLess(stage.index("end_gpu_pass_timer(GpuTimerPass::Shadow)"),
                        stage.index("Rhi::FrameStages::finish_shadow({m_internal_width, m_internal_height})"))
        self.assertIn("viewport(scene);", block(backend, "void finish_shadow("))
        for field in (".function = Rhi::DepthCompare::Greater", ".write_mask = true",
                      ".test_enabled = true", ".clip_origin = Rhi::ClipOrigin::LowerLeft",
                      ".clip_depth = Rhi::ClipDepth::ZeroToOne", ".clear_depth = 0.0",
                      ".cull_face = Rhi::CullFace::Back", ".cull_enabled = true"):
            self.assertIn(field, stage)

    def test_static_draw_queries_only_unknown_bindings_on_gbuffer_path(self):
        source = read(CLIENT / "rendering/rhi/gl/StaticDraw.cpp")
        state = block(source, "struct GlState")
        initialization = block(source, "StaticResources::StaticResources(")
        encode = block(source, "bool Gl::draw_static(")
        self.assertIn("GlState state(batch.caller)", encode)
        self.assertNotRegex(encode, r"glGet\w*\(GL_(?:DEPTH_|DRAW_FRAMEBUFFER)")
        self.assertIn("GlState state(nullptr)", initialization)
        known = block(state, "if (known_caller)")
        self.assertIn("draw_framebuffer = known_caller->draw_framebuffer", known)
        self.assertIn("RasterState::QueryWithKnownDepth(known_caller->depth)", known)
        raster = read(CLIENT / "rendering/rhi/gl/RasterState.cpp")
        partial = block(raster, "RasterState RasterState::QueryWithKnownDepth(")
        self.assertIn("state.depth = decode_depth(known)", partial)
        self.assertNotIn("QueryExternal(", partial)
        self.assertNotIn("GL_DEPTH_FUNC", partial)
        self.assertNotIn("GL_DEPTH_WRITEMASK", partial)
        self.assertNotIn("GL_DEPTH_TEST", partial)
        self.assertNotRegex(known, r"gl(?:Get\w*|IsEnabled)\s*\(")
        external = block(state, "else")
        self.assertIn("RasterState::QueryExternal()", external)
        self.assertIn("glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING", external)
        # No second depth/target query outside that explicit unknown boundary.
        remainder = state.replace(external, "")
        self.assertNotRegex(remainder, r"glGet\w*\(GL_(?:DEPTH_|DRAW_FRAMEBUFFER)")
        self.assertNotIn("glIsEnabled(GL_DEPTH_TEST)", remainder)
        self.assertIn("raster.Restore()", remainder)
        gbuffer = block(read(CLIENT / "rendering/passes/GBufferPass.cpp"),
                        "GBufferDrawStats GBufferPass::execute(")
        backend = read(CLIENT / "rendering/rhi/gl/GBufferDraw.cpp")
        caller = block(backend, "StaticCallerState authored_caller(")
        self.assertIn(".draw_framebuffer = Resources::name(target.owner, target.target)", caller)
        self.assertIn(".function = GL_GREATER", caller)
        self.assertLess(gbuffer.index(".begin_gbuffer("), gbuffer.index("Rhi::authored_caller(m_gbuffer)"))
        begin = block(backend, "bool Gl::begin_gbuffer(")
        self.assertIn("m_gbuffer, false, &authored_caller)", compact(gbuffer))
        for call in ("glEnable(GL_DEPTH_TEST)", "glDepthFunc(GL_GREATER)",
                     "glDepthMask(GL_TRUE)", "glBindFramebuffer(GL_FRAMEBUFFER, fbo)"):
            self.assertLess(begin.index(call), begin.index("glClear("))


class GlassRevealTargetWiring(unittest.TestCase):
    def test_donor_target_is_queried_and_validated_before_attachment(self):
        source = read(CLIENT / "rendering/rhi/gl/GlassDraw.cpp")
        create = compact(block(source, "bool GlassStorage::create_targets("))
        self.assertIn("glGetTextureParameteriv(offered, GL_TEXTURE_TARGET, &donor.target)",
                      create)
        self.assertIn("GlassRevealDonorMismatch( donor,", create)
        self.assertLess(create.index("GlassRevealDonorMismatch( donor,"),
                        create.index("glFramebufferTexture2D("))
        refusal = block(source, "if (const char* mismatch = GlassRevealDonorMismatch(")
        self.assertIn("m_reveal_borrowed = false;", refusal)
        self.assertIn('m_reveal_tex = m_reveal_borrowed ? offered : '
                      'make_target(GL_R16F, "oit.reveal");', create)
        queries = block(source, "if (donor.target == GL_TEXTURE_2D)")
        for parameter in ("GL_TEXTURE_WIDTH", "GL_TEXTURE_HEIGHT", "GL_TEXTURE_INTERNAL_FORMAT",
                          "GL_TEXTURE_MIN_FILTER", "GL_TEXTURE_MAG_FILTER"):
            self.assertIn(parameter, queries)

    def test_incomplete_borrowed_attachment_retries_private_once(self):
        source = read(CLIENT / "rendering/rhi/gl/GlassDraw.cpp")
        create = block(source, "bool GlassStorage::create_targets(")
        self.assertIn("RetryGlassRevealAttachment(m_reveal_borrowed, complete)", create)
        retry = compact(block(create, "if (RetryGlassRevealAttachment("))
        self.assertIn("m_reveal_borrowed = false;", retry)
        self.assertIn('m_reveal_tex = make_target(GL_R16F, "oit.reveal");', retry)
        self.assertIn("glFramebufferTexture2D( GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, "
                      "GL_TEXTURE_2D, m_reveal_tex, 0);", retry)
        self.assertIn("complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;",
                      retry)
        self.assertLess(retry.index("m_reveal_borrowed = false;"),
                        retry.index('m_reveal_tex = make_target('))
        self.assertLess(retry.index("glFramebufferTexture2D("),
                        retry.index("complete = glCheckFramebufferStatus("))
        self.assertNotIn("glDeleteTextures", retry)
        self.assertLess(create.index("if (RetryGlassRevealAttachment("), create.index("if (!complete)"))
        self.assertEqual(create.count("RetryGlassRevealAttachment("), 1)
        failure = block(create, "if (!complete)")
        for statement in ("glBindFramebuffer(GL_FRAMEBUFFER, 0);",
                          "glDeleteFramebuffers(1, &m_fbo);", "m_fbo = 0;", "return false;"):
            self.assertIn(statement, failure)
        destroy = block(source, "~GlassStorage(")
        self.assertIn("if (m_reveal_tex && !m_reveal_borrowed)", destroy)


class GlassUniformLocationWiring(unittest.TestCase):
    def test_glass_resolves_the_selected_generation_once_before_the_pane_loop(self):
        adapter = read(CLIENT / "rendering/rhi/gl/GlassDraw.cpp")
        raw_draw = block(adapter, "bool Gl::draw_glass(")
        draw = compact(re.sub(r"//[^\n]*", "", raw_draw))
        loop = "for (const GlassPaneItem& pane : draw.panes)"
        self.assertLess(draw.index("capture->variant(draw.diagnostic_source, false)->handle()"),
                        draw.index("bind_program(program);"))
        self.assertLess(draw.index("bind_program(program);"), draw.index("pane_locations("))
        self.assertLess(draw.index("GlassPaneBindings diagnostic_pane_locations;"),
                        draw.index("pane_locations("))
        self.assertIn("pane_locations( program == draw.program ? draw.bindings : "
                      "diagnostic_pane_locations, program)", draw)
        self.assertEqual(draw.count("pane_locations("), 1)
        self.assertLess(draw.index("pane_locations("), draw.index(loop))
        self.assertIn('"u_model", "u_tint", "u_thickness", "u_opacity"', adapter)
        cache = block(adapter, "const auto& pane_locations(")
        refresh = block(cache, "if (cache.program != program)")
        self.assertIn("Gl::program_name(program)", refresh)
        self.assertIn("glGetUniformLocation(name, kPaneUniformNames[i])", refresh)
        self.assertIn("cache.program = program;", refresh)
        panes = block(draw, loop)
        self.assertNotIn("set_uniform(", panes)
        self.assertNotIn("glGetUniformLocation", panes)
        for call in ("glUniformMatrix4fv(pane_loc[kPaneModel], 1, GL_FALSE, &pane.model[0][0]);",
                     "glUniform3fv(pane_loc[kPaneTint], 1, &pane.tint[0]);",
                     "glUniform1f(pane_loc[kPaneThickness], pane.thickness);",
                     "glUniform1f(pane_loc[kPaneOpacity], pane.opacity);"):
            self.assertIn(call, panes)
        source = read(CLIENT / "rendering/passes/GlassOitPass.cpp")
        self.assertIn(".bindings = m_pane_locations", block(source, "void GlassOitPass::execute_accum("))
        for reset in ("build_accum_shader", "destroy"):
            self.assertIn("m_pane_locations = {};", block(source, f"void GlassOitPass::{reset}("))

    def test_tint_resolves_once_before_cascades_and_keeps_clear_only_frames_query_free(self):
        source = read(CLIENT / "rendering/rhi/gl/ShadowDraw.cpp")
        encode = block(source, "bool Gl::draw_shadow(")
        setup = block(encode, "if (any_tint && panes)")
        self.assertEqual(encode.count("cache.tint.Get("), 1)
        self.assertIn("cache.tint.Get(draw.tint,", setup)
        self.assertIn("PassParameterCache<ProgramHandle, TintParameters> tint;", source)
        for name, kind in (("u_model", "GL_FLOAT_MAT4"), ("u_tint", "GL_FLOAT_VEC3"),
                           ("u_thickness", "GL_FLOAT"), ("u_lightSpaceMatrix", "GL_FLOAT_MAT4")):
            self.assertIn(f'location(tint_program, "{name}", {kind})', setup)
        self.assertLess(encode.index("cache.tint.Get("), encode.index("draw_tint("))
        tint = block(source, "void draw_tint(")
        self.assertLess(tint.index("bind_program(draw.tint)"), tint.index("for (int i ="))
        self.assertNotRegex(tint, r"location\(|glGetUniformLocation|\.Get\(|set(?:Mat4|Vec3|Float)\(")
        cascades = compact(block(tint, "for (int i ="))
        self.assertIn("if (!quad) continue;", cascades)
        self.assertLess(cascades.index("if (!quad)"), cascades.index("glUniformMatrix4fv("))
        self.assertIn("glUniformMatrix4fv(tint.matrix, 1, GL_FALSE, &draw.matrices[index][0][0]);", cascades)
        panes = block(cascades, "for (const GlassPaneItem& pane : draw.panes)")
        for call in ("glUniformMatrix4fv(tint.model, 1, GL_FALSE, &pane.model[0][0]);",
                     "glUniform3fv(tint.color, 1, &pane.tint[0]);",
                     "glUniform1f(tint.thickness, pane.thickness);",
                     "AttributedGl::Submit(glDrawArrays,"):
            self.assertIn(call, panes)


class SweepCameraInputWiring(unittest.TestCase):
    def test_hold_covers_event_polling_driving_and_nested_capture(self):
        loop = block(read(CLIENT / "main_client.cpp"),
                     "while (!glfwWindowShouldClose(window))")
        hold = ("const UiInputRouter::GameplayInputHold sweep_input_hold( "
                "uiInputRouter, scenario_config.world_visual_sweep() || "
                "scenario_config.temporal_audit);")
        self.assertTrue(hold in compact(loop), "sweep input hold must begin the frame scope")
        prefix = loop[:loop.index("const UiInputRouter::GameplayInputHold")]
        self.assertFalse(re.sub(r"//[^\n]*", "", prefix).strip())
        for consumer in ("glfwPollEvents()", "onGameStateInGame(deltaTime)",
                         "onPreRenderWorldSweep()", "onPostRenderCapture(deltaTime)"):
            self.assertIn(consumer, loop)
        callbacks = read(CLIENT / "app/InputCallbacks.cpp")
        refresh = block(callbacks, "void RefreshInputOwnership(")
        changed = block(refresh, "if (b.router->SetOwnership(ownership))")
        self.assertIn("app.input.firstMouse = true;", changed)
        # The changed revision closes the body's gate, which drops queued input.
        self.assertLess(refresh.index(changed), refresh.index("b.localBody->OnGate(gate);"))
        for signature in ("void mouse_callback(", "void scroll_callback("):
            callback = compact(block(callbacks, signature))
            owner = ("const auto owner = bindings.router ? bindings.router->PointerOwner() : "
                     "InputOwner::Gameplay;")
            gate = "if (owner != InputOwner::Gameplay && owner != InputOwner::FreeCamera) return;"
            self.assertIn(owner, callback)
            self.assertIn(gate, callback)
            self.assertLess(callback.index(owner), callback.index(gate))
            self.assertLess(callback.index(gate), callback.index("ProcessMouse"))
        router = read(CLIENT / "app/UiInputRouter.cpp")
        self.assertIn("return m_gameplayInputHeld ? InputOwner::Unfocused : Owner();",
                      compact(block(router, "InputOwner UiInputRouter::PointerOwner(")))
        # The body takes key events only through its gate, which a held input closes.
        self.assertIn("return !m_gameplayInputHeld && Owner() == InputOwner::Gameplay;",
                      compact(block(router, "bool UiInputRouter::GameplayAllowed(")))
        self.assertIn("const auto gate = Input::MakeGamepadGate(*b.router);", refresh)
        gate_header = read(CLIENT / "input/GamepadGate.h")
        self.assertIn("router.GameplayAllowed()", block(gate_header, "MakeGamepadGate("))


class ScenarioGeometryMaskWiringTests(unittest.TestCase):
    def test_water_evidence_is_required_only_for_submitted_forward_water(self):
        capture = read(CLIENT / "core/ScenarioRunnerCapture.cpp")
        reader = block(capture, "SkyPixelMask ReadScenarioSkyMask(")
        predicate = re.search(r"if \((include_water.*?)\) \{", reader, re.S).group(1)
        for include_water, water_layer, water_draws in itertools.product(
                (False, True), (False, True), (0, 1, 2**64 - 1)):
            with self.subTest(include_water=include_water, water_layer=water_layer,
                              water_draws=water_draws):
                required = cpp_expression(predicate, **{
                    "include_water": include_water,
                    "pipeline.isolation_config().renders(IsolationLayer::Water)": water_layer,
                    "pipeline.get_last_render_pass_stats().water_draws": water_draws,
                })
                self.assertEqual(required, include_water and water_layer and water_draws != 0)
        # Dry frames still need readable depth; submitted water never bypasses
        # validity or extent checks, including a missing or stale replay.
        self.assertLess(reader.index("!Rhi::read_capture_depth("), reader.index("if (include_water"))
        water = block(reader, "if (include_water")
        self.assertIn("!water.valid() || water.width != width || water.height != height", water)
        self.assertIn("return {};", water)
        self.assertIn("BuildSkyPixelMask(depth, width, height, water.pixels)", water)
        self.assertNotIn("capture_diagnostics_enabled()", reader)
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        self.assertIn("m_last_render_pass_stats = {};",
                      block(pipeline, "void RenderPipeline::prepare_frame("))
        self.assertIn("m_last_render_pass_stats.water_draws += water_stats.water_draws;",
                      block(pipeline, "void RenderPipeline::execute_stage_water("))

    def test_sky_clear_value_does_not_erase_finite_geometry(self):
        harness = read(CLIENT / "core/RuntimeScenarioHarness.cpp")
        classifier = compact(block(harness, "SkyPixelMask BuildSkyPixelMask("))
        self.assertIn("depth[index] == 0.0f", classifier)
        self.assertIn("water_coverage[index] == 0", classifier)
        self.assertIn("!std::isfinite(value)", classifier)
        self.assertIn("depth.size() != count", classifier)
        self.assertNotIn("PixelLuminance", classifier)
        self.assertNotIn("IsBelowHorizonSkyPixel", harness)

    def test_capture_reads_matching_depth_before_colour_and_replay(self):
        capture = read(CLIENT / "core/ScenarioRunnerCapture.cpp")
        reader = block(capture, "SkyPixelMask ReadScenarioSkyMask(")
        self.assertIn("!Rhi::read_capture_depth(pipeline.gbuffer(),", reader)
        depth = block(read(CLIENT / "rendering/rhi/gl/ReadPixels.cpp"), "bool read_capture_depth(")
        self.assertIn("DiagnosticSource source(gbuffer,", depth)
        self.assertIn("return source.read_aov(DiagnosticAov::Depth, destination);", depth)
        colour = block(capture, "bool ScenarioRunnerImpl::readScenarioPixels(")
        self.assertIn("!Rendering::Rhi::read_backbuffer_rgb8(width, height, pixels)", colour)
        self.assertIn('return refuseScenarioCapture("scenario_color_readback_unavailable")', colour)
        self.assertLess(reader.index("DiagnosticReadbackBudget("), reader.index("std::vector<float> depth"))
        self.assertIn("pipeline.internal_width()", reader)
        self.assertIn("pipeline.internal_height()", reader)
        self.assertIn("water.valid()", reader)
        for method in ("capturePlayerView", "captureFarLodHorizon", "captureCreatureSlice",
                       "captureSkinnedMeshVisual"):
            body = block(capture, "void ScenarioRunnerImpl::" + method + "(")
            self.assertLess(body.index("ReadScenarioSkyMask("), body.index("!readScenarioPixels("))
            self.assertIn('refuseScenarioCapture("scenario_geometry_readback_unavailable")', body)
        paired = block(capture, "void ScenarioRunnerImpl::captureFarLodHorizon(")
        self.assertLess(paired.index("ReadScenarioSkyMask("), paired.index("render_far_world_off_pair("))
        self.assertIn("&off_mask", paired)
        self.assertNotIn("off_pixels", paired)
        # A failed paired far-OFF readback must refuse the capture before any
        # analysis can treat the missing baseline as cancelling nothing.
        off_read = paired.index("const auto off_mask = ReadScenarioSkyMask(")
        off_guard = paired.index("!off_mask.valid_for(screenshot_width, screenshot_height)", off_read)
        off_refusal = paired.index('refuseScenarioCapture("scenario_geometry_readback_unavailable")',
                                   off_guard)
        off_analysis = paired.index("AnalyzeFarLodHorizonSkySliver(", off_read)
        self.assertLess(off_guard, off_refusal)
        self.assertLess(off_refusal, off_analysis)
        self.assertIn("return;", paired[off_refusal:off_analysis])

    def test_far_on_bundle_is_published_before_the_paired_replay_rewrites_the_gbuffer(self):
        capture = read(CLIENT / "core/ScenarioRunnerCapture.cpp")
        paired = block(capture, "void ScenarioRunnerImpl::captureFarLodHorizon(")
        self.assertEqual(paired.count("writeScenarioPixels("), 1)
        replay = paired.index("render_far_world_off_pair(")
        # The distant-ON RGB read, then its diagnostic publication, then the replay.
        self.assertLess(paired.index("!readScenarioPixels("), paired.index("writeScenarioPixels("))
        self.assertLess(paired.index("writeScenarioPixels("), replay)
        self.assertIn("far_on_published", paired[:replay])
        self.assertIn("if (far_on_published)", paired[replay:])
        self.assertNotIn("writeScenarioPixels(", paired[replay:])
        pipeline = read(CLIENT / "rendering/RenderPipeline.cpp")
        pair = block(pipeline, "bool RenderPipeline::render_far_world_off_pair(")
        retire = block(pair, "const ReplayRollback retire_diagnostics(")
        self.assertIn("end_diagnostic_capture();", retire)
        self.assertIn("if (gbuffer_rewritten)", retire)
        self.assertLess(pair.index("const ReplayRollback retire_diagnostics("),
                        pair.index("RunFarWorldReplay("))
        run = compact(pair[pair.index("RunFarWorldReplay("):])
        self.assertIn("gbuffer_rewritten = true; dispatch_stages(camera);", run)

    def test_scenario_captures_pin_native_render_scale_over_every_other_source(self):
        main = read(CLIENT / "main_client.cpp")
        # Verdict captures pin too: their limits were calibrated without internal upscaling.
        self.assertIn("const bool pin_native_render_scale = scenario_config.requires_pinned_capture() "
                      "|| capture_verdict;", compact(main))
        self.assertIn("perf_profile, environment_render_scale, volumetric_override, "
                      "pin_native_render_scale);", main)
        header = read(CLIENT / "app/GraphicsSessionOverrides.h")
        function = compact(block(header, "GraphicsSessionOverrides("))
        self.assertIn("bool pin_native_scale = false", compact(header))
        self.assertLess(function.index("environment_scale"),
                        function.index('if (pin_native_scale) overrides["render_scale"] = 1.0;'))
        # Startup re-reads LUMIN_RENDER_SCALE, so the pin is restored before any capture frame.
        startup = main.index("renderPipeline.startup(")
        restore = main.index("renderPipeline.set_render_scale(1.0f);")
        self.assertLess(startup, restore)
        self.assertLess(restore, main.index("window_host.present()"))
        self.assertIn("if (pin_native_render_scale && renderPipeline.render_scale() != 1.0f)",
                      main[restore - 200:restore])
        config = read(CLIENT / "core/RuntimeScenarioConfig.h")
        self.assertEqual(compact(block(config, "bool requires_pinned_capture() const")),
                         "return active();")

    def test_producers_identify_geometry_and_water_replay_uses_active_program(self):
        for filename in ("PlayerViewSmoke", "FarLodHorizonSmoke", "CreatureSliceSmoke"):
            source = read(CLIENT / ("core/scenarios/" + filename + ".cpp"))
            self.assertIn('{"sky_classifier", "reversed_z_depth_water"}', source)
        water = read(CLIENT / "rendering/passes/WaterPass.cpp")
        execute = block(water, "WaterDrawStats WaterPass::execute(")
        self.assertLess(execute.index("capture->variant("), execute.index(".program = draw_shader->handle()"))
        adapter = read(CLIENT / "rendering/rhi/gl/WaterDraw.cpp")
        draw = block(adapter, "WaterResult Gl::draw_water(")
        self.assertIn("program_name(draw.program)", draw)
        self.assertIn('glGetUniformLocation(program, "u_model")', block(draw, "if (previous != draw.program)"))
        self.assertLess(draw.index("bind_program(draw.program)"), draw.index("capture_visibility(draw, depth, model_location)"))
        self.assertIn("glUniformMatrix4fv(model_location", block(adapter, "WaterDrawStats submit("))
        self.assertNotIn('m_water_shader->setMat4("u_model"', execute)

    def test_refusals_never_throw_and_every_producer_reports_missing_coverage(self):
        water = read(CLIENT / "rendering/passes/WaterPass.cpp")
        execute = block(water, "WaterDrawStats WaterPass::execute(")
        self.assertNotIn("std::runtime_error", execute)
        self.assertNotIn("throw ", execute)
        refusal_branch = block(execute, "if (!draw_shader || !draw_shader->IsValid())")
        self.assertLess(refusal_branch.index("Rhi::water_shader_unavailable();"), refusal_branch.index("return {};"))
        adapter = read(CLIENT / "rendering/rhi/gl/WaterDraw.cpp")
        self.assertIn("begin_water(); end_water();", compact(block(adapter, "void water_shader_unavailable(")))
        restore = block(adapter, "void end_water(")
        for call in ("glDepthMask(GL_TRUE);", "glDisable(GL_BLEND);", "glEnable(GL_CULL_FACE);"):
            self.assertIn(call, restore)
        for reason in ("water_shader_unavailable", "water_submission_transform_unavailable",
                       "water_submission_chunk_unavailable"):
            self.assertIn(reason, execute)
        refused = execute[execute.index("if (!refusal.empty())"):]
        self.assertLess(refused.index("capture->unsupported("),
                        refused.index("capture->clear_current_identity()"))
        self.assertLess(refused.index("capture->clear_current_identity()"),
                        refused.index("capture->write_current("))
        waterfall = read(CLIENT / "rendering/passes/WaterfallPass.cpp")
        self.assertIn('"waterfall_shader_unavailable"', waterfall)
        self.assertIn("AnyLiveSheet(m_live_factors)", waterfall)
        glass = read(CLIENT / "rendering/passes/GlassOitPass.cpp")
        self.assertIn("class PaneCoverageRefusal", glass)
        self.assertIn('"glass_accumulation_unavailable"', glass)
        accum = block(glass, "execute_accum(")
        self.assertLess(accum.index("PaneCoverageRefusal pane_coverage;"),
                        accum.index("pane_coverage.disarm();"))

    def test_variant_budget_covers_every_producer_variant_call_site(self):
        header = read(CLIENT / "rendering/GBufferTargets.h")
        self.assertIn("static constexpr std::size_t kMaxVariants = 16;", header)
        sites = 0
        for directory in ("rendering/passes", "rendering/rhi/gl"):
            for path in sorted((CLIENT / directory).glob("*.cpp")):
                sites += read(path).count("capture->variant(")
        # Each call site is one distinct producer variant at most, so the combined producer set
        # always fits under the bounded budget.
        self.assertEqual(sites, 12)
        self.assertLessEqual(sites, 16)

    def test_remaining_capture_consumers_require_matching_masks(self):
        capture = read(CLIENT / "core/ScenarioRunnerCapture.cpp")
        for method in ("captureWaterVisual", "captureMaterialVisual", "writeScenarioBackbuffer"):
            body = block(capture, "ScenarioRunnerImpl::" + method + "(")
            self.assertIn("ReadScenarioSkyMask(", body)
            self.assertIn('refuseScenarioCapture("scenario_geometry_readback_unavailable")', body)
        pins = block(capture, "void ScenarioRunnerImpl::onPreRenderCapturePins(")
        water_capture = pins[:pins.index("set_water_visibility_capture_enabled(true)")]
        for scenario in ("lod_ground", "lod_seam_arrival", "water_visual", "material_visual",
                         "window_mode_stress", "skinned_mesh_visual"):
            self.assertIn("scenario_config." + scenario + "_smoke()", water_capture)

    def test_remaining_classifiers_validate_and_use_depth_eligibility(self):
        harness = read(CLIENT / "core/RuntimeScenarioHarness.cpp")
        material = read(CLIENT / "core/scenarios/MaterialLodAnalysis.cpp")
        for source, methods in (
            (harness, ("AnalyzeScreenshotPixels", "AnalyzeWaterReflection", "AnalyzeWaterLuminance",
                       "AnalyzeLodHolePixels")),
            (material, ("AnalyzeMaterialPixels", "BuildMaterialHeatmap")),
        ):
            for method in methods:
                body = block(source, method + "(const std::vector<unsigned char>& pixels,")
                self.assertIn("ValidateScenarioPixelBuffers(pixels, sky_mask, width, height)", body)
                self.assertIn("sky_mask.pixels[", body)
        for predicate in ("IsDarkVoidPixel", "IsNearBlackPixel", "IsBackgroundBluePixel", "IsSeamSliverPixel"):
            self.assertNotIn(predicate, harness)
        for filename, signature in (("PlayerViewSmoke", "PlayerViewPixelStats AnalyzePlayerViewPixels("),
                                    ("FarLodHorizonSmoke", "FarLodBoundaryBandStats AnalyzeFarLodBoundaryBand(")):
            source = read(CLIENT / ("core/scenarios/" + filename + ".cpp"))
            self.assertNotIn("pixels[offset] <= 2u", block(source, signature))
        player = read(CLIENT / "core/scenarios/PlayerViewSmoke.cpp")
        self.assertIn('{"void_predicate", "reversed_z_depth_water"}', player)

    def test_backbuffer_stats_require_geometry_before_readback_and_publish_after_success(self):
        harness = read(CLIENT / "core/RuntimeScenarioHarness.cpp")
        writer = block(harness, "bool WriteBackbufferPpm(")
        self.assertIn("sky_mask == nullptr", writer)
        self.assertIn("!sky_mask->valid_for(width, height)", writer)
        self.assertLess(writer.index("sky_mask == nullptr"), writer.index("!Rendering::Rhi::read_backbuffer_rgb8("))
        self.assertLess(writer.index("!sky_mask->valid_for(width, height)"), writer.index("!Rendering::Rhi::read_backbuffer_rgb8("))
        self.assertLess(writer.index("if (!WritePixelBufferPpm("), writer.index("*out_stats = stats"))
        self.assertLess(writer.index("if (!WritePixelBufferPpm("), writer.index("*out_lod_hole_stats = hole_stats"))


class PortableRecorderAndCacheTests(unittest.TestCase):
    def test_artifact_errors_and_optional_program_cache_never_skip(self):
        for filename, suite, names in (
            ("RuntimeRecorderArtifactWrite_test.cpp", "RuntimeRecorderArtifactWrite", (
                "BootMetricsReportJsonWriteFailure", "BootMetricsReportCsvWriteFailure",
                "FrameRecorderReportsJsonWriteFailure", "FrameRecorderReportsCsvWriteFailure")),
            ("render_smoke_test.cpp", "RenderSmokeTest", (
                "ProgramBinaryCacheColdStoreWarmHitFallbackAndParity",
                "ComputeProgramBinaryCacheColdStoreWarmHitFallbackAndDisabled",
                "ShaderProgramsCarryCentralLabelsIncludingCachePath")),
        ):
            source = read(ROOT / "test/rendering" / filename)
            for name in names:
                with self.subTest(test=name):
                    body = block(source, f"TEST({suite}, {name})")
                    self.assertNotIn("GTEST_SKIP", mask_cpp(body))


class IsolationBackdropCoverageTests(unittest.TestCase):
    """Exercise the shipping CLI with bounded, synthetic same-frame artifacts."""

    def fixture(self, directory, colour=(25, 70, 150), covered=8):
        path = Path(directory) / "frame.ppm"
        # 10 x 10: sky ROI has 30 pixels, geometry ROI has 40 (not 30).
        path.write_bytes(b"P6\n10 10\n255\n" + bytes((0, 255, 0)) * 60 + bytes(colour) * 40)
        evidence = {
            "schema": "luminumbra.capture_coverage.v1", "file": path.name,
            "width": 10, "height": 10, "classifier": "reversed_z_depth_water",
            "geometry_roi": {"x0": 0, "y0_from_top": 6, "x1": 10, "y1_from_top": 10,
                             "pixels": 40, "covered_pixels": covered},
            "future_field": {"accepted": True},
        }
        self.write_evidence(path, evidence)
        return path, evidence

    def write_evidence(self, path, evidence):
        Path(str(path) + ".coverage.json").write_text(json.dumps(evidence), encoding="utf-8")

    def run_gate(self, path, expect_geometry=True):
        output = path.parent / "decision.json"
        process = subprocess.run(
            [sys.executable, "-I", "-B", str(ROOT / "tools/gates/check-isolation-backdrop.py"),
             "greenscreen", str(output), str(expect_geometry).lower(), str(path)],
            capture_output=True, text=True, check=False, timeout=HANG_GUARD_SECONDS)
        result = json.loads(output.read_text(encoding="utf-8"))
        self.assertEqual(process.returncode, 0 if result["passed"] else 1, process.stderr)
        return result

    def test_coverage_controls_geometry_independently_of_colour(self):
        with tempfile.TemporaryDirectory() as directory:
            for colour in ((25, 70, 150), (0, 255, 0), (0, 0, 0), (10, 13, 10)):
                with self.subTest(colour=colour):
                    path, _ = self.fixture(directory, colour)
                    result = self.run_gate(path)
                    self.assertTrue(result["passed"], result)
                    self.assertEqual(result["frames"][0]["geometry_frac"], 0.2)
            path, _ = self.fixture(directory, covered=0)
            result = self.run_gate(path)
            self.assertFalse(result["passed"])
            self.assertIn("isolated geometry layer absent", result["failures"][0])
            # A sky-only isolation still checks backdrop colour and requires evidence.
            self.assertTrue(self.run_gate(path, expect_geometry=False)["passed"])

    def test_colour_only_fixture_refuses_for_both_geometry_modes(self):
        with tempfile.TemporaryDirectory() as directory:
            path, _ = self.fixture(directory)
            Path(str(path) + ".coverage.json").unlink()
            for expect_geometry in (True, False):
                result = self.run_gate(path, expect_geometry)
                self.assertFalse(result["passed"])
                self.assertIn("geometry evidence refused", result["failures"][0])

    def test_coverage_does_not_replace_injected_backdrop_assertion(self):
        with tempfile.TemporaryDirectory() as directory:
            path, _ = self.fixture(directory)
            path.write_bytes(b"P6\n10 10\n255\n" + bytes((25, 70, 150)) * 100)
            result = self.run_gate(path)
            self.assertFalse(result["passed"])
            self.assertIn("backdrop override not applied", result["failures"][0])

    def test_exact_geometry_and_fill_thresholds(self):
        with tempfile.TemporaryDirectory() as directory:
            path, _ = self.fixture(directory, covered=2)
            pixels = bytearray(path.read_bytes())
            pixels[-300:-297] = bytes((25, 70, 150))
            path.write_bytes(pixels)  # 29/30 backdrop pixels still exceeds 95%.
            self.assertTrue(self.run_gate(path)["passed"])
            pixels[-297:-294] = bytes((25, 70, 150))
            path.write_bytes(pixels)  # 28/30 is below 95%.
            self.assertFalse(self.run_gate(path)["passed"])
            path, _ = self.fixture(directory, covered=1)
            self.assertFalse(self.run_gate(path)["passed"])

    def test_incompatible_partial_and_invalid_evidence_refuses(self):
        mutations = (("schema", "unknown"), ("classifier", "colour"), ("file", "other.ppm"),
                     ("width", 11), ("height", 9), ("width", True), ("geometry_roi", None),
                     ("x0", 1), ("x1", 9), ("y0_from_top", 7), ("y1_from_top", 9),
                     ("pixels", 30), ("covered_pixels", -1), ("covered_pixels", 41),
                     ("covered_pixels", True), ("covered_pixels", 1e38),
                     ("covered_pixels", None))
        with tempfile.TemporaryDirectory() as directory:
            for field, value in mutations:
                with self.subTest(field=field, value=value):
                    path, evidence = self.fixture(directory)
                    target = evidence if field in evidence else evidence["geometry_roi"]
                    target[field] = value
                    self.write_evidence(path, evidence)
                    self.assertFalse(self.run_gate(path)["passed"])
            for raw in (b"{", b"[]", b" " * 4097, b"[" * 1500 + b"]" * 1500):
                path, _ = self.fixture(directory)
                Path(str(path) + ".coverage.json").write_bytes(raw)
                self.assertFalse(self.run_gate(path)["passed"])
            path, _ = self.fixture(directory)
            sidecar = Path(str(path) + ".coverage.json")
            sidecar.unlink()
            sidecar.mkdir()
            self.assertFalse(self.run_gate(path)["passed"])

    def test_crlf_and_nonregular_evidence(self):
        with tempfile.TemporaryDirectory() as directory:
            path, _ = self.fixture(directory)
            path.write_bytes(path.read_bytes().replace(b"P6\n10 10\n255\n",
                                                      b"P6\r\n10 10\r\n255\r\n"))
            self.assertTrue(self.run_gate(path)["passed"])
            path.unlink()
            self.assertFalse(self.run_gate(path)["passed"])
            path, _ = self.fixture(directory)
            if hasattr(os, "mkfifo"):
                sidecar = Path(str(path) + ".coverage.json")
                sidecar.unlink()
                os.mkfifo(sidecar)
                self.assertFalse(self.run_gate(path)["passed"])
                sidecar.unlink()
                path.unlink()
                os.mkfifo(path)
                self.assertFalse(self.run_gate(path)["passed"])

    def test_partial_invalid_and_mismatched_ppm_refuses(self):
        with tempfile.TemporaryDirectory() as directory:
            for payload in (b"", b"P3\n10 10\n255\n", b"P6\n10\n255\n",
                            b"P6\n0 10\n255\n", b"P6\n4097 10\n255\n",
                            b"P6\n10 1\n255\n", b"P6\n10 10\n256\n",
                            b"P6\n10 10\n255\n" + bytes(299),
                            b"P6\n10 10\n255\n" + bytes(301)):
                with self.subTest(payload_size=len(payload)):
                    path, _ = self.fixture(directory)
                    path.write_bytes(payload)
                    self.assertFalse(self.run_gate(path)["passed"])

    def test_producer_uses_retained_mask_and_exact_bottom_up_roi(self):
        capture = read(CLIENT / "core/ScenarioRunnerCapture.cpp")
        writer = block(capture, "bool WriteIsolationCoverage(")
        self.assertIn("mask.valid_for(mask.width, mask.height)", writer)
        self.assertIn("2 * mask.height / 3", writer)
        self.assertIn("mask.height - y0_from_top", writer)
        self.assertIn("covered_pixels += mask.pixels[index] == 0", writer)
        self.assertIn('"reversed_z_depth_water"', writer)
        self.assertIn("output.flush()", writer)
        self.assertIn("output.close()", writer)
        paired = block(capture, "void ScenarioRunnerImpl::captureFarLodHorizon(")
        self.assertIn("WriteIsolationCoverage(scenario_config.artifact_dir / relative_path,", paired)
        self.assertIn("sky_mask)", paired)
        skinned = block(capture, "void ScenarioRunnerImpl::captureSkinnedMeshVisual(")
        self.assertIn("skinned_mesh_mask_a = std::move(sky_mask)", skinned)
        self.assertIn("!skinned_mesh_mask_a.valid_for(screenshot_width, screenshot_height)", skinned)
        self.assertLess(skinned.index("AnalyzeSkinnedMeshCaptures("),
                        skinned.index("writeScenarioPixels("))
        source = read(CLIENT / "core/scenarios/SkinnedMeshVisualSmoke.cpp")
        self.assertNotIn("IsSkinnedSkyPixel", source)
        self.assertIn("ValidateScenarioPixelBuffers(pixels_a, mask_a, width, height)", source)
        self.assertIn("ValidateScenarioPixelBuffers(pixels_b, mask_b, width, height)", source)


if __name__ == "__main__":
    unittest.main()
