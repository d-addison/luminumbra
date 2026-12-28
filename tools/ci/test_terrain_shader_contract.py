"""Source and interval contracts for the shipping terrain G-buffer shader."""

import importlib.util
import json
import math
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]


def source(path):
    uncommented = re.sub(r"//[^\n]*|/\*.*?\*/", "",
                         (ROOT / path).read_text(encoding="utf-8"), flags=re.DOTALL)
    return re.sub(r"\s+", " ", uncommented)


class TerrainShaderContract(unittest.TestCase):
    def setUp(self):
        self.shader = source("res/shaders/g_buffer.frag")
        self.main = self.shader.split("void main()", 1)[1]
        self.terrain = self.shader.split("void terrainSurface(", 1)[1].split("void main()", 1)[0]

    def test_no_land_program_writes_fragment_depth(self):
        # One assignment, even behind a branch, turns off the early depth test for every draw of
        # the program. It cost 40 ms per frame on distant land (#2978).
        listing = json.loads((ROOT / "tools/ci/shader_programs.json").read_text(encoding="utf-8"))
        shaders = set()
        for program in listing["programs"]:
            if any(layout.startswith("gbuffer_") for layout in program.get("layouts", ())):
                shaders.update(name for name in program["stages"] if name.endswith(".frag"))
        self.assertIn("g_buffer.frag", shaders)
        for name in list(shaders):
            shaders.update(re.findall(r'#include "([^"]+)"', (ROOT / "res/shaders" / name).read_text(
                encoding="utf-8")))
        for name in sorted(shaders):
            with self.subTest(shader=name):
                self.assertNotIn("gl_FragDepth", source(f"res/shaders/{name}"))

    def test_far_draw_record_std430_matches_cpp_layout_assertions(self):
        header = source("src/luminumbra_client/rendering/FarVolumeGpuBackend.h")
        cpp_record = re.search(r"struct alignas\(\d+\) FarDrawRecord \{ (.*?) \};", header)
        self.assertIsNotNone(cpp_record)
        self.assertEqual(cpp_record[1].split(";")[-1].strip(), "")
        cpp_members = []
        for declaration in cpp_record[1].split(";")[:-1]:
            member = re.fullmatch(r".+?\s+(\w+)(?:\{\}| = 0)", declaration.strip())
            self.assertIsNotNone(member, declaration)
            cpp_members.append(member[1])
        cpp_offsets = re.findall(
            r"static_assert\(offsetof\(FarDrawRecord, (\w+)\) == (\d+)\);", header)
        self.assertEqual([name for name, _ in cpp_offsets], cpp_members,
                         "Every CPU member needs an offsetof assertion in declaration order")
        cpp_size = re.search(r"static_assert\(sizeof\(FarDrawRecord\) == (\d+)\);", header)
        cpp_alignment = re.search(r"static_assert\(alignof\(FarDrawRecord\) == (\d+)\);", header)
        self.assertIsNotNone(cpp_size)
        self.assertIsNotNone(cpp_alignment)

        # std430 scalar/vector sizes and base alignments, in bytes. A vec3
        # occupies 12 bytes; its following scalar can use the fourth word.
        types = {"float": (4, 4), "int": (4, 4), "uint": (4, 4),
                 "vec2": (8, 8), "vec3": (12, 16), "ivec3": (12, 16),
                 "vec4": (16, 16)}

        def aligned(value, alignment):
            return (value + alignment - 1) // alignment * alignment

        for path in ("res/shaders/g_buffer.vert", "res/shaders/g_buffer.frag"):
            with self.subTest(shader=path):
                shader = source(path)
                self.assertRegex(shader, r"layout\(std430, binding = \d+\) readonly buffer "
                                 r"\w+ \{ FarDrawRecord u_farRecords\[\]; \};")
                record = re.search(r"struct FarDrawRecord \{ (.*?) \};", shader)
                self.assertIsNotNone(record)
                self.assertEqual(record[1].split(";")[-1].strip(), "")
                offset, alignment = 0, 1
                offsets = []
                for declaration in record[1].split(";")[:-1]:
                    member = re.fullmatch(r"(\w+) (\w+)(?:\[(\d+)\])?", declaration.strip())
                    self.assertIsNotNone(member, declaration)
                    self.assertIn(member[1], types, "Extend the std430 parser for new types")
                    size, base_alignment = types[member[1]]
                    offset = aligned(offset, base_alignment)
                    offsets.append((member[2], offset))
                    alignment = max(alignment, base_alignment)
                    if member[3] is not None:
                        count = int(member[3])
                        self.assertGreater(count, 0)
                        size = aligned(size, base_alignment) * count
                    offset += size
                stride = aligned(offset, alignment)
                # Compare all three even when one differs, so the initial
                # failure identifies both missing fields and a bad stride.
                self.assertEqual((offsets, alignment, stride),
                                 ([(name, int(value)) for name, value in cpp_offsets],
                                  int(cpp_alignment[1]), int(cpp_size[1])))

    def test_compact_ladder_positions_normals_and_both_upload_layouts_match(self):
        vertex = source("res/shaders/g_buffer.vert")
        fragment = source("res/shaders/g_buffer.frag")
        header = source("src/luminumbra_client/rendering/FarTileVertex.h")
        for constant, value in (("kFarTileHorizontalDivisor", "32768.0"),
                                ("kFarTileVerticalDivisor", "8192.0")):
            self.assertIn(f"double {constant} = {value};", header)
            for shader in (vertex, fragment):
                self.assertIn(f"edge / {value}", shader)
        self.assertIn("vec3 localPosition = aPos; vec3 localNormal = aNormal.xyz;", vertex)
        self.assertIn("if (u_farWorldLadder == 1) { float edge = u_farUseRecords == 1 ? "
                      "u_farRecords[aFarRecord].tier_values.x : u_farTileEdge; "
                      "localPosition = aPos * vec3(edge / 32768.0, edge / 8192.0, edge / 32768.0); "
                      "localNormal = octDecode(aNormal.zw); }", vertex)
        self.assertIn("vec3 decoded = vec3(encoded.x, 1.0 - abs(encoded.x) - abs(encoded.y), encoded.y);", vertex)
        self.assertIn("if (decoded.y < 0.0)", vertex)
        self.assertIn("(1.0 - abs(decoded.zx))", vertex)
        self.assertIn("decoded.x < 0.0 ? -1.0 : 1.0, decoded.z < 0.0 ? -1.0 : 1.0", vertex)
        self.assertIn("return normalize(decoded);", vertex)
        self.assertIn("vs_out.FarTileLocalPos = u_farWorldLadder == 1 ? localPosition", vertex)
        self.assertIn("uint u_farVertexWords[];", fragment)
        self.assertIn("uint word = vertexBase + index * 3u;", fragment)
        self.assertIn("uint packedXY = u_farVertexWords[word];", fragment)
        self.assertIn("uint packedZ = u_farVertexWords[word + 1u];", fragment)
        self.assertIn("vec3(packedXY & 65535u, packedXY >> 16u, packedZ & 65535u)", fragment)
        backend = source("src/luminumbra_client/rendering/rhi/gl/FarUpload.cpp")
        self.assertIn("0, 4, GL_UNSIGNED_SHORT, GL_FALSE", backend)
        self.assertIn("1, 4, GL_BYTE, GL_TRUE, static_cast<GLuint>(kFarTileNormalAttributeOffset)", backend)
        self.assertIn("location, 4, GL_UNSIGNED_SHORT, GL_FALSE", backend)
        self.assertIn("location, 4, GL_BYTE, GL_TRUE", backend)
        self.assertIn("offsetof(FarTileVertex, material)", backend)
        storage = source("src/luminumbra_client/rendering/rhi/gl/SceneStorage.cpp")
        self.assertIn("payload.indices.size(), checked_sizes, sizeof(VoxelVertex)", storage)

    def test_refined_coverage_decodes_sixths_without_changing_flat_ids_or_plain_vertices(self):
        vertex = source("res/shaders/g_buffer.vert")
        self.assertIn("vs_out.MaterialID = aMaterialID;", vertex)
        self.assertIn("if ((aMaterialID & 0x80000000u) != 0u) { "
                      "vs_out.MaterialID = aMaterialID & 255u;", vertex)
        packed = re.search(r"vs_out.GroundWeights = vec4\(\(uvec4\(aMaterialID\) >> "
                           r"uvec4\((\d+)u, (\d+)u, (\d+)u, (\d+)u\)\) & (\d+)u\) / ([\d.]+);",
                           vertex)
        deep = re.search(r"vs_out.DeepslateWeight = float\(\(aMaterialID >> (\d+)u\) "
                         r"& (\d+)u\) / ([\d.]+);", vertex)
        self.assertIsNotNone(packed, "refined vertices need fractional coverage")
        self.assertIsNotNone(deep)
        shifts = [int(value) for value in packed.groups()[:4]] + [int(deep[1])]
        mask, divisor = int(packed[5]), float(packed[6])
        self.assertEqual((int(deep[2]), float(deep[3])), (mask, divisor))
        self.assertIn("} else { vs_out.GroundWeights = "
                      "vec4(equal(uvec4(aMaterialID), uvec4(1u, 2u, 3u, 4u))); "
                      "vs_out.DeepslateWeight = aMaterialID == 5u ? 1.0 : 0.0; }", vertex)
        kernel = source("src/luminumbra_client/rendering/NearTerrainRefinement.cpp")
        self.assertIn("if (vertex.material_id > 255u) { return false; }", kernel)
        foliage = source("src/luminumbra_client/rendering/FoliageGroundMesh.h")
        self.assertIn("return (v.material_id & 0x80000000u) != 0u ? "
                      "v.material_id & 255u : v.material_id;", foliage)
        self.assertIn("const u32 material = (c.material_id & 0x80000000u) != 0u ? "
                      "flat_id(c) : flat_id(a);", foliage)
        self.assertIn("if (material < 1 || material > 5 ||", foliage)
        encoding = re.search(r"return material >= (\d+)u && material <= (\d+)u \? "
                             r"numerator << \((\d+)u \+ (\d+)u \* \(material - (\d+)u\)\) : 0u;",
                             kernel)
        self.assertIsNotNone(encoding)
        first, last, offset, stride, origin = map(int, encoding.groups())
        self.assertEqual((first, last, origin), (1, 5, 1))
        self.assertEqual(shifts, [offset + stride * lane for lane in range(5)])
        for material in "ab":
            self.assertIn(f"GroundContribution({material}.material_id, 3u)", kernel)
        for material in "abc":
            self.assertIn(f"GroundContribution({material}.material_id, 2u)", kernel)
        # All byte IDs: natural lanes, absent lanes, water, crystal, far water
        # and unknown IDs. Half/third numerators never carry into another field.
        for a in range(256):
            for b in range(256):
                for materials in ((a, b), (a, b, 5)):
                    word = 0x80000000 | materials[-1]
                    for material in materials:
                        if first <= material <= last:
                            word += (6 // len(materials)) << (offset + stride * (material - origin))
                    self.assertEqual(word & 255, materials[-1])
                    actual = [((word >> shift) & mask) / divisor for shift in shifts]
                    expected = [materials.count(lane) / len(materials) for lane in range(1, 6)]
                    self.assertEqual(actual, expected)

    def test_projection_uses_face_and_slope_uses_smooth_normal_before_normal_mapping(self):
        # Collapsed relative derivatives retain a finite interpolated normal;
        # back-facing winding is aligned to the authored surface orientation.
        self.assertIn("extent > 1e-20 ? face * inversesqrt(extent) : smoothNormal", self.shader)
        self.assertIn("dot(n, smoothNormal) < 0.0 ? -n : n", self.shader)
        call = "terrain_surface_normal(fs_in.FragPos, normalize(fs_in.WorldNormal))"
        self.assertIn(call, self.main)
        self.assertLess(self.main.index(call), self.main.index("discard;"))
        self.assertIn("vec3 weights = triplanar_weights(u_macroRockOverlay == 1 ? surfaceN : worldN);",
                      self.terrain)
        self.assertIn("float geomSlope = worldN.y;", self.terrain)
        self.assertLess(self.terrain.index("float geomSlope"),
                        self.terrain.index("triplanar_normal("))
        for channel in ("albedo", "normal", "roughness"):
            self.assertIn(f"triplanar_{channel}(worldPos, "
                          + ("worldN, " if channel == "normal" else "") + "weights,",
                          self.terrain)

    def test_rock_coverage_is_continuous_across_faces_and_within_edited_triangles(self):
        # Evaluate the shipping slope selection and smoothstep interval. Shared
        # edge normals can agree while the adjacent MC face slopes differ; a
        # face-based selector then defeats the interpolated material coverage.
        selector = re.search(r"float geomSlope = (worldN|surfaceN)\.y;", self.terrain)
        self.assertIsNotNone(selector)
        blend = re.search(r"rockW = 1.0 - smoothstep\(([\d.]+) \+ jitter, "
                          r"([\d.]+) \+ jitter, geomSlope\);", self.terrain)
        self.assertIsNotNone(blend)
        low, high = float(blend[1]), float(blend[2])
        self.assertLess(low, high)

        def coverage(normal, face_slope, jitter):
            length = math.sqrt(sum(component * component for component in normal))
            slope = normal[1] / length if selector[1] == "worldN" else face_slope
            t = min(1, max(0, (slope - low - jitter) / (high - low)))
            return 1 - t * t * (3 - 2 * t)

        # Both natural-material paths must pass the original normalized normal,
        # never a previously mapped lane. Projection still uses the face normal.
        self.assertIn("vec3 worldN = normalize(fs_in.WorldNormal);", self.main)
        self.assertIn("vec3 geomN = worldN;", self.main)
        self.assertIn("vec3 laneN = geomN;", self.main)
        self.assertIn("surfaceN, laneN,", self.main)
        self.assertIn("surfaceN, worldN,", self.main)
        self.assertLess(self.terrain.index("float geomSlope"),
                        self.terrain.index("triplanar_normal("))
        vertex = source("res/shaders/g_buffer.vert")
        self.assertIn("vec3 WorldNormal;", vertex)
        self.assertNotIn("flat vec3 WorldNormal;", vertex)

        shared = (math.sqrt(1 - 0.65 ** 2), 0.65, 0)
        for jitter in (-0.09, 0, 0.09):
            with self.subTest(jitter=jitter):
                steep_face = coverage(shared, 0.1, jitter)
                gentle_face = coverage(shared, 0.99, jitter)
                self.assertAlmostEqual(steep_face, gentle_face)
                self.assertGreater(steep_face, 0)
                self.assertLess(steep_face, 1)
                self.assertEqual(coverage((1, 0, 0), 0.65, jitter), 1)
                self.assertEqual(coverage((0, 1, 0), 0.65, jitter), 0)
                self.assertEqual(coverage((0, -1, 0), 0.65, jitter), 1)
                # Perspective interpolation changes barycentric weights, but
                # the normalized interpolant must remain continuous for each.
                samples = [coverage((1 - i / 64, i / 64, 0), 0.65, jitter)
                           for i in range(65)]
                self.assertEqual(samples[0], 1)
                self.assertEqual(samples[-1], 0)
                for previous, current in zip(samples, samples[1:]):
                    self.assertGreaterEqual(previous, current)
                    # |d normalize(1-t,t)/dt| <= 2 and smoothstep's
                    # derivative <= 1.5, giving this analytic per-step bound.
                    self.assertLessEqual(previous - current, 3 / ((high - low) * 64))

    def test_face_derivatives_use_view_relative_positions_and_return_world_normals(self):
        helper = re.search(r"vec3 terrain_surface_normal\(vec3 viewPos, vec3 smoothNormal\) "
                           r"\{([^{}]+)\}", self.shader)
        self.assertIsNotNone(helper)
        self.assertIn("vec3 face = transpose(u_normalViewMatrix) * "
                      "cross(dFdx(viewPos), dFdy(viewPos));", helper[1])
        self.assertNotIn("WorldPos", helper[1])
        self.assertIn("terrain_surface_normal(fs_in.FragPos, normalize(fs_in.WorldNormal))",
                      self.main)
        # Every producer carries view space, including the unbiased ladder input.
        for vertex, transform in (
                ("g_buffer.vert", "view * worldPos"),
                ("instanced_mesh.vert", "view * worldPos"),
                ("skinned_mesh.vert", "viewModel * skinnedPos")):
            with self.subTest(vertex=vertex):
                text = source("res/shaders/" + vertex)
                self.assertIn(transform, text)
                self.assertIn("vs_out.FragPos = vec3(viewPos);", text)
                self.assertIn("gl_Position = projection * viewPos;", text)
        terrain_vertex = source("res/shaders/g_buffer.vert")
        self.assertIn("vec4 viewPos = u_farWorldLadder == 1 ? "
                      "vec4(mat3(view) * (localPosition + relativeOrigin), 1.0) : view * worldPos;",
                      terrain_vertex)
        self.assertIn("relativeOrigin = u_farRecords[aFarRecord].relative_origin;", terrain_vertex)
        self.assertIn("u_farWorldLadder == 1 && u_farUseRecords == 1", terrain_vertex)
        self.assertIn("layout(location = 8) in uint aFarRecord;", terrain_vertex)
        for vertex in ("g_buffer.vert", "instanced_mesh.vert", "skinned_mesh.vert"):
            self.assertIn("flat uint FarRecord;", source("res/shaders/" + vertex))
        self.assertIn("flat uint FarRecord;", self.shader)
        self.assertNotIn("gl_DrawID", terrain_vertex + self.shader)
        renderer = source("src/luminumbra_client/rendering/FarWorldRenderer.cpp")
        self.assertIn("const std::array<double, 3>& camera", renderer)
        self.assertIn("const auto draw_camera = FarDrawCamera(camera);", renderer)
        self.assertIn("camera_ = FarDrawCamera(camera);", renderer)
        self.assertIn("candidate.relative_origin[i] = static_cast<float>(origin[i] - draw_camera[i]);",
                      renderer)
        uniforms = source("src/luminumbra_client/rendering/passes/FarWorldPassUniforms.cpp")
        self.assertIn("parameters_.Prepare(command)", uniforms)
        self.assertIn("generation_ != shader_->ProgramGeneration()", uniforms)
        adapter = source("src/luminumbra_client/rendering/rhi/gl/FarDraw.cpp")
        self.assertIn('relative_ = glGetUniformLocation(program, "u_farRelativeOrigin");', adapter)
        self.assertIn('send( program_, "u_farRelativeOrigin", relative_, '
                      "glm::make_vec3(command.relative_origin.data()));", adapter)
        self.assertIn("glProgramUniform3fv(program, location, 1, glm::value_ptr(value));", adapter)
        self.assertIn("mat4 viewModel = view * model;", source("res/shaders/skinned_mesh.vert"))
        pass_source = source("src/luminumbra_client/rendering/passes/GBufferPass.cpp")
        for view in ("view", "static_view", "skinned_view"):
            self.assertIn(f'shader->setMat3("u_normalViewMatrix", glm::mat3({view}));', pass_source)
        self.assertIn("return glm::lookAt(Position, Position + Front, Up);",
                      source("src/luminumbra_client/rendering/Camera.h"))

    def test_face_normal_work_is_only_in_a_uniform_terrain_gate_before_discard(self):
        # Anchor the entire prologue: no varying branch or earlier discard may
        # surround the derivatives, including in the ladder program variant.
        self.assertRegex(self.main, r"^ \{ vec3 worldDx = dFdx\(fs_in.WorldPos\), "
                         r"worldDy = dFdy\(fs_in.WorldPos\); vec3 surfaceN = vec3\(0.0\); "
                         r"if \(u_macroRockOverlay == 1\) \{ "
                         r"surfaceN = terrain_surface_normal\([^;]+; \}")
        self.assertEqual(self.main.count("terrain_surface_normal("), 1)
        self.assertIn("uniform int u_macroRockOverlay = 0;", self.shader)
        # Props that reuse triplanar materials keep smooth projection weights;
        # foliage, authored UV models and untextured draws never consume the face.
        self.assertIn("triplanar_weights(u_macroRockOverlay == 1 ? surfaceN : worldN)",
                      self.terrain)
        self.assertLess(self.main.index("terrain_surface_normal("), self.main.index("discard;"))

    def test_steep_sand_has_defined_rock_coverage_and_flat_ground_is_preserved(self):
        guard = re.search(r"if \(u_macroRockOverlay == 1 && geomSlope < ([\d.]+) && "
                          r"materialId >= (\d+)u && materialId <= (\d+)u\)",
                          self.terrain)
        self.assertIsNotNone(guard)
        cutoff, first, last = float(guard[1]), int(guard[2]), int(guard[3])
        # Stone already has its own projection. Only Soil, Grass and Sand
        # need a second material evaluation on a slope.
        self.assertEqual((first, last), (2, 4))
        blend = re.search(r"rockW = 1.0 - smoothstep\(([\d.]+) \+ jitter, "
                          r"([\d.]+) \+ jitter, geomSlope\);", self.terrain)
        self.assertIsNotNone(blend, "GLSL smoothstep requires ascending edges")
        low, high = float(blend[1]), float(blend[2])
        jitter = re.search(r"float jitter = \(vnoise\(worldPos \* [\d.]+\) - 0.5\) "
                           r"\* ([\d.]+);", self.terrain)
        self.assertIsNotNone(jitter)
        radius = float(jitter[1]) / 2
        self.assertLess(low, high)
        self.assertAlmostEqual(cutoff, high + radius)
        for offset in (-radius, 0, radius):
            for slope, expected in ((-1, 1), (0, 1), (1, 0), (cutoff, 0)):
                with self.subTest(offset=offset, slope=slope):
                    t = min(1, max(0, (slope - low - offset) / (high - low)))
                    self.assertAlmostEqual(1 - t * t * (3 - 2 * t), expected)

    def test_rock_uses_its_own_calibration_and_scalar_roughness_fallback(self):
        self.assertIn("vec3 baseAlbedo = triplanar_albedo(worldPos, weights, texLayer, scale, "
                      "dx, dy, grain, coverage * (1.0 - rockW), materialId, relief);", self.terrain)
        self.assertIn("vec3 rockAlbedo = triplanar_albedo(worldPos, weights, rockTex, rockScale, "
                      "dx, dy, grain, coverage * rockW, 1u, rockRelief);",
                      self.terrain)
        self.assertIn("relief = mix(relief, rockRelief, rockW);", self.terrain)
        calibration = "baseAlbedo *= albedoScale * albedoTint;"
        self.assertEqual(self.terrain.count(calibration), 1)
        self.assertLess(self.terrain.index("baseAlbedo = mix(baseAlbedo, triplanar_albedo(detailPos,"),
                        self.terrain.index(calibration))
        self.assertLess(self.terrain.index(calibration), self.terrain.index("if (rockW > 0.002)"))
        self.assertIn("if (rockW == 1.0 && texInfo.a > 0.5) { materialId = 1u; "
                      "matIndex = 1.0 / 255.0;", self.terrain)
        self.assertIn("rockAlbedo *= rockAlbedoScale * rockAlbedoTint;", self.terrain)
        for row in (2, 3):
            self.assertRegex(self.terrain, rf"vec2\(1.0\s*/\s*255.0, lutRowV\({row}\)\)")
        self.assertIn("albedo = baseAlbedo;", self.terrain)
        self.assertNotIn("albedo = baseAlbedo *", self.terrain)
        self.assertRegex(self.terrain, r"float rockRough = u_terrainRoughnessValid == 1\s*"
                         r"\? triplanar_roughness\([^;]+\)\s*: rockProps.g;")
        self.assertIn("baseRoughness = mix(baseRoughness, rockRough, rockW);", self.terrain)
        self.assertIn("metallic = mix(metallic, rockProps.r, rockW);", self.terrain)

    def test_each_albedo_projection_blurs_relative_to_its_own_mip(self):
        albedo = self.shader.split("vec3 triplanar_albedo(", 1)[1].split(
            "vec3 triplanar_normal(", 1)[0]
        self.assertIn("vec3 baseLod =", albedo)
        self.assertIn("vec3 blurLod = baseLod + kDetailBlurLod + u_lodBias;", albedo)
        self.assertIn("vec2 texSize = vec2(textureSize(u_terrainTextures, 0).xy);", albedo)
        self.assertIn("vec3 baseLod = max(log2(max(footprint, vec3(1e-8))), vec3(0.0));", albedo)
        footprints = ", ".join(
            f"max(length(dx.{plane} * scale * texSize), length(dy.{plane} * scale * texSize))"
            for plane in ("zy", "xz", "xy"))
        self.assertIn(f"vec3 footprint = vec3( {footprints});", albedo)
        self.assertNotIn("textureQueryLod(", albedo)
        for axis in "xyz":
            self.assertIn(f"vec3(uv_{axis}, layer), blurLod.{axis})", albedo)

    def test_rotated_grain_budget_includes_material_and_projection_splits(self):
        albedo = self.shader.split("vec3 triplanar_albedo(", 1)[1].split(
            "vec3 triplanar_normal(", 1)[0]
        limits = re.search(r"float cutoff = mix\(([\d.]+), ([\d.]+), "
                           r"smoothstep\(([\d.]+), ([\d.]+), weights.y\)\);", albedo)
        self.assertIsNotNone(limits)
        steep, flat, low, high = map(float, limits.groups())
        self.assertLess(low, high)
        self.assertGreaterEqual(steep, 1 / 3)
        self.assertGreaterEqual(flat, 1 / 2)
        self.assertIn("weights * share", albedo)
        self.assertEqual(albedo.count("grainSample("), 3)
        for axis, uv in zip("xyz", ("zy", "xz", "xy")):
            self.assertIn(f"if (w.{axis} > 0.0) delta += w.{axis} * "
                          f"(grainSample(worldPos.{uv}, dx.{uv}, dy.{uv},", albedo)
        self.assertIn("grain, w, relief, laneRock", self.main)
        self.assertIn("grain, coverage * (1.0 - rockW)", self.terrain)
        self.assertIn("grain, coverage * rockW", self.terrain)
        for weights in ((0, 1, 0), (.5, 0, .5), (0, 0, 1), (.05, .9, .05)):
            t = min(1, max(0, (weights[1] - low) / (high - low)))
            cutoff = steep + (flat - steep) * t * t * (3 - 2 * t)
            # A single layer should still get detail on a diagonal cliff.
            self.assertGreater(sum(axis > cutoff for axis in weights), 0)
            for lanes in ((1,), (.5, .5), (.34, .33, .33), (.6, .2, .1, .1)):
                for rock in (0, .4, .5, .9, 1):
                    taps = sum(axis * lane * source > cutoff for axis in weights
                               for lane in lanes for source in (rock, 1 - rock))
                    self.assertLessEqual(taps, 1 if weights[1] == 1 else 2)

    def test_all_surface_evaluations_receive_the_shared_face_normal(self):
        self.assertIn("vec3 dx, vec3 dy, vec3 surfaceN, inout vec3 worldN", self.terrain)
        calls = re.findall(r"terrainSurface\(([^;]+)\);", self.main)
        self.assertEqual(len(calls), 2)
        for material in ("uint(lane + 1)", "fs_in.MaterialID"):
            call = next(value for value in calls if value.startswith(material + ","))
            self.assertTrue(call.startswith(material +
                            ", fs_in.WorldPos, worldDx, worldDy, surfaceN, "))

    def test_only_terrain_draws_opt_into_slope_material_substitution(self):
        self.assertIn("uniform int u_macroRockOverlay = 0;", self.shader)
        pass_source = source("src/luminumbra_client/rendering/passes/GBufferPass.cpp")
        self.assertIn('shader->setInt("u_macroRockOverlay", 1);', pass_source)
        self.assertIn('shader->setInt("u_macroRockOverlay", 0);', pass_source)
        specs = source("test/rendering/pipeline_program_specs.h")
        for vertex in ("g_buffer.vert", "instanced_mesh.vert", "skinned_mesh.vert"):
            self.assertRegex(specs, '"' + re.escape(vertex) + '", "g_buffer.frag"')
        self.assertIn("LUMINUMBRA_FAR_WORLD_LADDER", source("test/rendering/render_smoke_test.cpp"))

    def test_shader_changes_run_this_registered_suite_on_both_ci_platforms(self):
        spec = importlib.util.spec_from_file_location("terrain_ci_paths", ROOT / "tools/ci/ci_paths.py")
        gate = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(gate)
        self.assertIn("tools/ci/test_terrain_shader_contract.py", gate.PYTHON_TESTS)
        for path in ("res/shaders/g_buffer.vert", "res/shaders/g_buffer.frag",
                     "src/luminumbra_client/rendering/FarVolumeGpuBackend.h"):
            self.assertTrue(gate.needs_python(path), path)
        cmake = source("tools/CMakeLists.txt")
        self.assertRegex(cmake, r"NAME TerrainShaderContract\s+COMMAND "
                         r'"\$\{Python3_EXECUTABLE\}" -I -B\s+'
                         r'"\$\{CMAKE_CURRENT_SOURCE_DIR\}/ci/test_terrain_shader_contract.py"')
        for workflow in ("ci.yml", "windows-build.yml"):
            text = (ROOT / ".github/workflows" / workflow).read_text(encoding="utf-8")
            self.assertIn("tools/ci/ci_paths.py python-tests", text)


if __name__ == "__main__":
    unittest.main()
