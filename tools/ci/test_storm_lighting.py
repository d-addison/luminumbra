"""Check the shipping bindings between strike selection and the deferred material pass."""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
RENDER = ROOT / "src/luminumbra_client/rendering"
SHADERS = ROOT / "res/shaders"


def source(path):
    text = path.read_text(encoding="utf-8")
    return " ".join(re.sub(r"//[^\n]*|/\*.*?\*/", "", text, flags=re.S).split())


class StormLightingContract(unittest.TestCase):
    def test_local_light_budget_and_strike_prefix_reach_the_same_shader(self):
        budget = source(RENDER / "ClusteredLights.h")
        pipeline = source(RENDER / "RenderPipeline.cpp")
        upload = source(RENDER / "passes/LightingPass.cpp")
        shader = source(SHADERS / "lighting_pass.frag")
        limit = re.search(r"kLegacyUniformLightLimit = (\d+);", budget)
        self.assertIsNotNone(limit)
        self.assertIn(f"#define MAX_POINT_LIGHTS {limit[1]} ", shader)
        self.assertIn("uniform PointLight u_pointLights[MAX_POINT_LIGHTS];", shader)
        self.assertIn("GatherFramePointLights( cands, enabled ? m_lightning_state : quiet, "
                      "m_point_lights_this_frame)", pipeline)
        self.assertIn("ctx.point_lights = &m_point_lights_this_frame; "
                      "ctx.strike_light_count = m_last_render_pass_stats.strike_lights;", pipeline)
        self.assertIn("std::min(ctx.strike_light_count, point_light_count)", upload)
        for name, value in (("u_pointLightCount", "point_light_count"),
                            ("u_strikeLightCount", "strike_count")):
            self.assertIn(f'setInt("{name}", static_cast<int>({value}))', upload)
            self.assertIn(f"uniform int {name};", shader)
        self.assertIn("i < u_strikeLightCount && u_cloudShadowEnabled != 0", shader)

    def test_flash_brdf_receives_the_weathered_surface(self):
        terrain = source(SHADERS / "g_buffer.frag")
        material = source(SHADERS / "surface_weather.glsl")
        shader = source(SHADERS / "lighting_pass.frag")
        self.assertIn("applySurfaceWeather(gAlbedoRoughness, fs_in.WorldPos", terrain)
        self.assertIn("material.rgb *= 1.0 - wet", material)
        self.assertRegex(material, r"material\.a -= [^;]+\* wet\);")
        self.assertIn("vec4 albedoData = texture(gAlbedoRoughness, TexCoords);", shader)
        self.assertIn("float Roughness = clamp(albedoData.a,", shader)
        self.assertIn("float a = Roughness * Roughness; float a2 = a * a;", shader)
        loop = shader.split("for (int i = 0; i < u_pointLightCount; ++i)", 1)[1]
        self.assertIn("cloudCoverageAt(footprint) * u_cloudShadowStrength", loop)
        self.assertIn("Lo += CalculateLightContribution(L_point, V, Normal, F0, Albedo, "
                      "Metallic, a2, k, radiance);", loop)


if __name__ == "__main__":
    unittest.main()
