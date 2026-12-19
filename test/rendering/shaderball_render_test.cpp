// Shader-ball capture: renders one ball and one cloth sample for every finish class of
// tools/blender/kit_finish_presets.json under every pinned lighting rig, through the
// production static geometry and lighting passes. This test only captures. The band
// logic lives in tools/shaderball/band_check.py, which the software GL runner invokes on
// the output directory.
#include "core/Environment.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <gtest/gtest.h>
#include <luminumbra/rendering/StaticRenderer.h>
#include <nlohmann/json.hpp>
#include <numbers>
#include <string>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;
using Json = nlohmann::json;
namespace fs = std::filesystem;

constexpr std::uint32_t kWidth = 160;
constexpr std::uint32_t kHeight = 120;
constexpr std::uint32_t kClothTexels = 16;

Json LoadJson(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("cannot read " + path.string());
    return Json::parse(in);
}

RenderView View() {
    RenderViewDescription d;
    d.width = kWidth;
    d.height = kHeight;
    d.revision = 1;
    d.near_plane = .1;
    d.far_plane = 100;
    const auto projection = glm::perspectiveRH_ZO(glm::radians(45.0), 4.0 / 3.0, 100.0, .1);
    std::copy_n(glm::value_ptr(projection), 16, d.projection.begin());
    return RenderView::Validate(d);
}

std::shared_ptr<StaticMesh> Sphere() {
    constexpr int kRings = 24, kSegments = 48;
    constexpr float kRadius = 1.0f;
    auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = "shaderball-sphere";
    for (int ring = 0; ring <= kRings; ++ring) {
        const float v = static_cast<float>(ring) / kRings;
        const float phi = v * std::numbers::pi_v<float>;
        for (int seg = 0; seg <= kSegments; ++seg) {
            const float u = static_cast<float>(seg) / kSegments;
            const float theta = u * 2 * std::numbers::pi_v<float>;
            const std::array<float, 3> n{
                std::sin(phi) * std::cos(theta), std::cos(phi), std::sin(phi) * std::sin(theta)};
            mesh->vertices.push_back(
                {{n[0] * kRadius, n[1] * kRadius, n[2] * kRadius - 3.0f}, n, {u, 1 - v}});
        }
    }
    for (int ring = 0; ring < kRings; ++ring)
        for (int seg = 0; seg < kSegments; ++seg) {
            const auto a = static_cast<std::uint32_t>(ring * (kSegments + 1) + seg);
            const auto b = a + kSegments + 1;
            mesh->indices.insert(mesh->indices.end(), {a, a + 1, b, a + 1, b + 1, b});
        }
    return mesh;
}

std::shared_ptr<StaticMesh> Cloth() {
    auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = "shaderball-cloth";
    mesh->vertices = {{{-1.2f, -.9f, -3}, {0, 0, 1}, {0, 0}},
                      {{1.2f, -.9f, -3}, {0, 0, 1}, {1, 0}},
                      {{1.2f, .9f, -3}, {0, 0, 1}, {1, 1}},
                      {{-1.2f, .9f, -3}, {0, 0, 1}, {0, 1}}};
    mesh->indices = {0, 1, 2, 0, 2, 3};
    return mesh;
}

std::uint8_t Byte(double value) {
    return static_cast<std::uint8_t>(std::lround(std::clamp(value, 0.0, 1.0) * 255.0));
}

double SrgbEncode(double linear) {
    linear = std::clamp(linear, 0.0, 1.0);
    return linear <= 0.0031308 ? linear * 12.92 : 1.055 * std::pow(linear, 1 / 2.4) - 0.055;
}

std::array<double, 3> Rgb(const Json& value) {
    return {value.at(0).get<double>(), value.at(1).get<double>(), value.at(2).get<double>()};
}

void NearestNoMips(StaticMaterial& material) {
    for (auto& binding : material.textures) {
        binding.sampler.min_filter = 9728;
        binding.sampler.mag_filter = 9728;
        binding.sampler.wrap_s = 33071;
        binding.sampler.wrap_t = 33071;
    }
}

std::shared_ptr<StaticMaterial> BallMaterial(const Json& ball) {
    auto material = std::make_shared<StaticMaterial>();
    material->identity = "shaderball-ball";
    const auto rgb = Rgb(ball.at("base_color"));
    material->base_color = {rgb[0], rgb[1], rgb[2], 1};
    material->metallic = ball.at("metallic").get<double>();
    material->roughness = ball.at("roughness").get<double>();
    NearestNoMips(*material);
    return material;
}

// The loader needs a complete chain down to one texel. The samplers read level zero only,
// so the box-filtered tail never reaches a captured pixel.
std::vector<StaticMip> MipChain(StaticMip base) {
    std::vector<StaticMip> chain;
    chain.push_back(std::move(base));
    while (chain.back().width > 1 || chain.back().height > 1) {
        const auto& src = chain.back();
        StaticMip next{std::max(1u, src.width / 2), std::max(1u, src.height / 2), {}};
        for (std::uint32_t y = 0; y < next.height; ++y)
            for (std::uint32_t x = 0; x < next.width; ++x)
                for (std::uint32_t c = 0; c < 4; ++c) {
                    unsigned total = 0;
                    for (std::uint32_t dy = 0; dy < 2; ++dy)
                        for (std::uint32_t dx = 0; dx < 2; ++dx) {
                            const auto sx = std::min(src.width - 1, x * 2 + dx);
                            const auto sy = std::min(src.height - 1, y * 2 + dy);
                            total += src.rgba8[(sy * src.width + sx) * 4 + c];
                        }
                    next.rgba8.push_back(static_cast<std::uint8_t>((total + 2) / 4));
                }
        chain.push_back(std::move(next));
    }
    return chain;
}

// 2x2-texel weave: base colour A/B and the roughness/metallic low/high ends alternate
// together, so every band the class limits constrain appears in the capture.
std::shared_ptr<StaticMaterial> ClothMaterial(const Json& cloth) {
    auto base = std::make_shared<StaticTexture>();
    base->identity = "shaderball-cloth-base";
    base->encoding = StaticEncoding::Srgb;
    auto mr = std::make_shared<StaticTexture>();
    mr->identity = "shaderball-cloth-mr";
    mr->encoding = StaticEncoding::Linear;
    StaticMip base_mip{kClothTexels, kClothTexels, {}};
    StaticMip mr_mip{kClothTexels, kClothTexels, {}};
    const auto a = Rgb(cloth.at("base_a")), b = Rgb(cloth.at("base_b"));
    for (std::uint32_t y = 0; y < kClothTexels; ++y)
        for (std::uint32_t x = 0; x < kClothTexels; ++x) {
            const bool weave = (((x >> 1) + (y >> 1)) & 1) != 0;
            const auto& rgb = weave ? b : a;
            for (double channel : rgb)
                base_mip.rgba8.push_back(Byte(SrgbEncode(channel)));
            base_mip.rgba8.push_back(255);
            mr_mip.rgba8.insert(
                mr_mip.rgba8.end(),
                {255,
                 Byte(cloth.at(weave ? "roughness_hi" : "roughness_lo").get<double>()),
                 Byte(cloth.at(weave ? "metallic_hi" : "metallic_lo").get<double>()),
                 255});
        }
    base->mips = MipChain(std::move(base_mip));
    mr->mips = MipChain(std::move(mr_mip));
    auto material = std::make_shared<StaticMaterial>();
    material->identity = "shaderball-cloth";
    material->metallic = 1;
    material->roughness = 1;
    NearestNoMips(*material);
    material->textures[static_cast<std::size_t>(StaticTextureRole::BaseColor)].texture = base;
    material->textures[static_cast<std::size_t>(StaticTextureRole::MetallicRoughness)].texture = mr;
    return material;
}

std::shared_ptr<const StaticDrawSnapshot> Snapshot(std::shared_ptr<StaticMesh> mesh,
                                                   std::shared_ptr<StaticMaterial> material) {
    auto scene = std::make_shared<StaticDrawSnapshot>();
    scene->revision = 1;
    StaticDraw draw;
    draw.key = {"instance", "node", 0};
    draw.mesh = std::move(mesh);
    draw.material = std::move(material);
    draw.normal = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    scene->draws.push_back(std::move(draw));
    return scene;
}

StaticLightRig LoadRig(const Json& rig) {
    StaticLightRig out;
    out.sun_direction = rig.at("sun_direction").get<std::array<float, 3>>();
    out.sun_color = rig.at("sun_color").get<std::array<float, 3>>();
    out.sun_intensity = rig.at("sun_intensity").get<float>();
    out.sky_ambient = rig.at("sky_ambient").get<std::array<float, 3>>();
    out.moon_illumination = rig.at("moon_illumination").get<float>();
    out.exposure = rig.at("exposure").get<float>();
    if (rig.contains("moon_direction")) {
        out.moon_direction = rig.at("moon_direction").get<std::array<float, 3>>();
        out.moon_radiance = rig.at("moon_radiance").get<std::array<float, 3>>();
    }
    return out;
}

template<class T>
void Put(std::ofstream& out, const std::vector<T>& values) {
    out.write(reinterpret_cast<const char*>(values.data()),
              static_cast<std::streamsize>(values.size() * sizeof(T)));
}

void WritePlanes(const fs::path& path, const StaticFrame& frame) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out.write("LUMSBP1\n", 8);
    const std::array<std::uint32_t, 2> size{kWidth, kHeight};
    for (auto v : size)
        for (int i = 0; i < 4; ++i)
            out.put(static_cast<char>((v >> (8 * i)) & 0xff)); // Little endian.
    Put(out, frame.coverage8);
    Put(out, frame.material.albedo_rgb);
    Put(out, frame.material.roughness);
    Put(out, frame.material.metallic);
    Put(out, frame.material.emissive_rgb);
}

// Rows follow the frame: row zero is the bottom image row.
void WritePpm(const fs::path& path, const StaticFrame& frame) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << "P6\n" << kWidth << " " << kHeight << "\n255\n";
    for (std::size_t i = 0; i < static_cast<std::size_t>(kWidth) * kHeight; ++i)
        out.write(reinterpret_cast<const char*>(&frame.rgba8[i * 4]), 3);
}

bool SamePlanes(const StaticFrame& a, const StaticFrame& b) {
    return a.rgba8 == b.rgba8 && a.coverage8 == b.coverage8 &&
           a.material.albedo_rgb == b.material.albedo_rgb &&
           a.material.roughness == b.material.roughness &&
           a.material.metallic == b.material.metallic &&
           a.material.emissive_rgb == b.material.emissive_rgb;
}

struct Spec {
    std::string id, finish_class, shape, kind;
    Json material; // As the manifest records it; band_check compares it with the preset.
    std::shared_ptr<StaticMesh> mesh;
    std::shared_ptr<StaticMaterial> render_material;
};

TEST(ShaderBallCapture, EveryFinishClassUnderEveryPinnedRig) {
    const auto output_env = Luminumbra::Core::ReadEnvironment("LUMINUMBRA_SHADERBALL_OUTPUT");
    if (!output_env || output_env->empty())
        GTEST_SKIP() << "set LUMINUMBRA_SHADERBALL_OUTPUT (the software GL runner does)";
    const fs::path out_dir(*output_env);
    const fs::path root(STATIC_PREVIEW_RESOURCE_ROOT);
    const auto presets = LoadJson(root / "tools/blender/kit_finish_presets.json");
    const auto rigs = LoadJson(root / "tools/shaderball/rigs.json");

    StaticRenderer renderer(STATIC_PREVIEW_RESOURCE_ROOT, true);
    const auto view = View();

    Json manifest = {{"schema", "luminumbra.shaderball.manifest.v1"},
                     {"renderer", "static_renderer_llvmpipe"},
                     {"width", kWidth},
                     {"height", kHeight},
                     {"rigs", Json::array()},
                     {"samples", Json::array()}};
    std::vector<std::pair<std::string, StaticLightRig>> live;
    for (const auto& rig : rigs.at("rigs")) {
        if (rig.contains("pending")) {
            manifest["rigs"].push_back({{"id", rig.at("id")},
                                        {"status", "pending"},
                                        {"requires", rig.at("pending").at("requires")}});
            continue;
        }
        manifest["rigs"].push_back({{"id", rig.at("id")}, {"status", "captured"}});
        live.emplace_back(rig.at("id").get<std::string>(), LoadRig(rig));
    }
    ASSERT_FALSE(live.empty());

    std::vector<Spec> specs;
    for (const auto& [name, entry] : presets.at("classes").items()) {
        if (entry.value("capture", "") == "pending") {
            for (const char* shape : {"ball", "cloth"})
                manifest["samples"].push_back({{"id", name + "." + shape},
                                               {"finish_class", name},
                                               {"shape", shape},
                                               {"kind", "class"},
                                               {"status", "pending"},
                                               {"reason", entry.value("pending_reason", "")}});
            continue;
        }
        const auto& ball = entry.at("ball");
        specs.push_back({name + ".ball",
                         name,
                         "ball",
                         "class",
                         {{"base_color", ball.at("base_color")},
                          {"metallic", ball.at("metallic")},
                          {"roughness", ball.at("roughness")}},
                         Sphere(),
                         BallMaterial(ball)});
        specs.push_back({name + ".cloth",
                         name,
                         "cloth",
                         "class",
                         {{"cloth", entry.at("cloth")}},
                         Cloth(),
                         ClothMaterial(entry.at("cloth"))});
    }

    // Deliberate defect: a matte-class ball that is glossy, bright and metallic. The band
    // check must flag it on every axis, which proves the detector can see.
    const auto& matte = presets.at("classes").at("matte_dielectric").at("ball");
    Json bad = {{"base_color", {.97, .97, .97}}, {"metallic", .8}, {"roughness", .12}};
    auto fixture = BallMaterial(matte);
    fixture->base_color = {.97, .97, .97, 1};
    fixture->metallic = .8;
    fixture->roughness = .12;
    specs.push_back(
        {"fixture.out_of_band", "matte_dielectric", "ball", "fixture", bad, Sphere(), fixture});

    // Emissive marker: an otherwise matte ball that glows, so the night rig must show it.
    auto marker = BallMaterial(matte);
    marker->emissive = {1.0, .55, .15}; // The loader caps each factor at 1.
    specs.push_back({"marker.emissive",
                     "matte_dielectric",
                     "ball",
                     "emissive",
                     {{"base_color", matte.at("base_color")},
                      {"metallic", matte.at("metallic")},
                      {"roughness", matte.at("roughness")}},
                     Sphere(),
                     marker});

    for (const auto& spec : specs) {
        const auto scene = Snapshot(spec.mesh, spec.render_material);
        Json sample = {{"id", spec.id},
                       {"finish_class", spec.finish_class},
                       {"shape", spec.shape},
                       {"kind", spec.kind},
                       {"status", "captured"},
                       {"material", spec.material},
                       {"planes", "planes/" + spec.id + ".lsbp"},
                       {"frames", Json::object()}};
        bool identical = true;
        for (std::size_t i = 0; i < live.size(); ++i) {
            StaticRenderOptions options;
            options.rig = live[i].second;
            options.read_material_planes = (i == 0);
            const auto frame = renderer.Render(view, scene, options);
            ASSERT_EQ(frame.rgba8.size(), std::size_t{kWidth} * kHeight * 4) << spec.id;
            WritePpm(out_dir / live[i].first / (spec.id + ".ppm"), frame);
            sample["frames"][live[i].first] = live[i].first + "/" + spec.id + ".ppm";
            if (i == 0) {
                WritePlanes(out_dir / sample["planes"].get<std::string>(), frame);
                // The same inputs must give the same bytes: no timing, no history.
                const auto again = renderer.Render(view, scene, options);
                identical = SamePlanes(frame, again);
                EXPECT_TRUE(identical) << spec.id << " is not repeatable";
            }
        }
        sample["repeat_identical"] = identical;
        manifest["samples"].push_back(std::move(sample));
    }
    std::ofstream(out_dir / "manifest.json", std::ios::binary) << manifest.dump(2) << "\n";
}

} // namespace
