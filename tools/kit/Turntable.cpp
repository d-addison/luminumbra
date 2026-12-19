// Offline inspection only. The same StaticDrawPass and LightingPass used by
// authored statics supply both the review image and the diagnostic attachments.
#include "rendering/ExposureModel.h"
#include "rendering/SkyAtmosphereLut.h"
#include "rendering/SunLightModel.h"
#include "rendering/TimeOfDayModel.h"
#include <luminumbra/rendering/StaticRenderer.h>

#ifdef LUMINUMBRA_TURNTABLE_STANDALONE
// In the client library the pipeline translation unit owns this implementation.
#include "rendering/SkyAtmosphereLut.ipp"
#endif

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
using namespace Luminumbra::Rendering;
using Json = nlohmann::json;
constexpr int kPixels = 192;

std::array<float, 3> Channels(glm::vec3 value) {
    return {value.r, value.g, value.b};
}

StaticInspection Dawn() {
    // Equinox shortly after sunrise. The day factor is fully on at this
    // elevation, so the neutral-season mix reduces to the scaled LUT integral.
    const auto sun = ComputeSunGeometry(.78f, 0);
    SkyAtmosphereLut sky;
    if (!sky.initialize(-sun.direction) || sun.sunIntensity != 1)
        throw std::runtime_error("dawn sky LUT unavailable");
    const auto light =
        SunBaseHue() *
        SunIrradiance(sky.sun_transmittance(sun.upFactor), sky.sun_transmittance(1), sun.upFactor);
    const auto ambient = glm::max(sky.sky_ambient() * 8.49f, TwilightAmbientFloor(sun.upFactor));
    StaticInspection rig;
    rig.light_direction = Channels(sun.direction);
    rig.light_color = Channels(light);
    rig.sky_ambient = Channels(ambient);
    return rig;
}

struct Bounds {
    glm::dvec3 low{std::numeric_limits<double>::max()};
    glm::dvec3 high{std::numeric_limits<double>::lowest()};

    void Include(const StaticDraw& draw) {
        const auto& mesh = *draw.mesh;
        const auto model = glm::make_mat4(draw.model.data());
        // Compare in mesh space, before a mirrored node flips the front face.
        for (std::size_t i = 0; i < mesh.indices.size(); i += 3) {
            glm::dvec3 positions[3];
            glm::dvec3 normal(0);
            for (std::size_t j = 0; j < 3; ++j) {
                const auto& vertex = mesh.vertices.at(mesh.indices[i + j]);
                normal += glm::dvec3(glm::make_vec3(vertex.normal.data()));
                positions[j] = glm::make_vec3(vertex.position.data());
                const glm::dvec3 world(model * glm::dvec4(positions[j], 1));
                low = glm::min(low, world);
                high = glm::max(high, world);
            }
            const auto face = glm::cross(positions[1] - positions[0], positions[2] - positions[0]);
            if (glm::dot(face, normal) < 0)
                throw std::runtime_error("inverted normals on " + draw.material_id + " triangle " +
                                         std::to_string(i / 3));
        }
    }

    RenderView Camera(int azimuth, int elevation) const {
        const double radius = .55 * glm::length(high - low);
        if (!(radius >= .001))
            throw std::runtime_error("frame coverage: degenerate bounds");
        const double a = glm::radians(double(azimuth)), e = glm::radians(double(elevation));
        const glm::dvec3 direction(
            std::sin(a) * std::cos(e), std::sin(e), std::cos(a) * std::cos(e));
        const auto center = (low + high) * .5;
        const auto view =
            glm::lookAtRH(center + direction * (3 * radius), center, glm::dvec3(0, 1, 0));
        RenderViewDescription camera;
        camera.width = camera.height = kPixels;
        camera.revision = 1;
        camera.near_plane = radius;
        camera.far_plane = 5 * radius;
        const auto projection =
            glm::orthoRH_ZO(-radius, radius, -radius, radius, camera.far_plane, camera.near_plane);
        std::copy_n(glm::value_ptr(view), 16, camera.view.begin());
        std::copy_n(glm::value_ptr(projection), 16, camera.projection.begin());
        return RenderView::Validate(camera);
    }
};

struct Distribution {
    double sum = 0, low = 1, high = 0;
    void Add(double value) {
        sum += value;
        low = std::min(low, value);
        high = std::max(high, value);
    }
    Json Report(std::size_t count) const {
        if (!count)
            return nullptr;
        // On a flat patch, accumulated roundoff can move the mean outside
        // the observed range by a few ulps.
        const auto mean = std::clamp(sum / static_cast<double>(count), low, high);
        return {{"min", low}, {"mean", mean}, {"max", high}};
    }
};

double Specular(const StaticInspection& inspection, std::size_t offset) {
    const auto& data = inspection.specular_rgba;
    if (data[offset + 3] != 1)
        throw std::runtime_error("missing specular pixel");
    return .2126 * data[offset] + .7152 * data[offset + 1] + .0722 * data[offset + 2];
}

Json Measure(const StaticFrame& frame, const StaticInspection& inspection, std::ostream& images) {
    Distribution luminance, saturation;
    std::size_t count = 0;
    double peak = 0;
    const auto& color = frame.rgba8;
    const auto& base = inspection.albedo_roughness;
    for (int y = kPixels - 1; y >= 0; --y) {
        for (int x = 0; x < kPixels; ++x) {
            const auto i = static_cast<std::size_t>(y * kPixels + x);
            const auto p = 4 * i;
            images.write(reinterpret_cast<const char*>(color.data() + p), 3);
            if (!frame.coverage8[i])
                continue;
            ++count;
            const auto r = color[p], g = color[p + 1], b = color[p + 2];
            const auto hi = std::max({r, g, b});
            const auto magenta = [p](const auto& v) {
                return v[p] >= 240 && v[p + 1] <= 12 && v[p + 2] >= 240;
            };
            // The lighting shader floors surface channels to 4/255.
            if (hi <= 4 || magenta(base) || magenta(color))
                throw std::runtime_error(std::string(hi <= 4 ? "black" : "magenta") + " pixel at " +
                                         std::to_string(x) + "," + std::to_string(kPixels - 1 - y));
            const auto linear = [](double channel) {
                return std::pow(channel / 255, 2.2);
            };
            luminance.Add(.2126 * linear(r) + .7152 * linear(g) + .0722 * linear(b));
            saturation.Add(1.0 - double(std::min({r, g, b})) / hi);
            peak = std::max(peak, Specular(inspection, p));
        }
    }
    return {{"covered_pixels", count},
            {"coverage", double(count) / (kPixels * kPixels)},
            {"luminance", luminance.Report(count)},
            {"saturation", saturation.Report(count)},
            {"specular_peak", peak}};
}

// Compare the same material at normal incidence and sixty degrees off-axis.
// A fixed flat sample removes silhouette and camera dependence from the lobe
// check. Reuse a real triangle's UV so an unused part of an atlas cannot win.
Json Finish(StaticRenderer& renderer, const StaticDraw& draw) {
    auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = "sample/" + draw.material_id;
    glm::vec2 uv(0);
    for (std::size_t i = 0; i < 3; ++i)
        uv += glm::make_vec2(draw.mesh->vertices.at(draw.mesh->indices.at(i)).uv.data()) / 3.f;
    for (const auto position : {glm::vec3(-1, -1, 0), glm::vec3(1, -1, 0), glm::vec3(0, 1, 0)})
        mesh->vertices.push_back({Channels(position), {0, 0, 1}, {uv.x, uv.y}});
    mesh->indices = {0, 1, 2};
    auto scene = std::make_shared<StaticDrawSnapshot>();
    auto& sample = scene->draws.emplace_back();
    sample.mesh = mesh;
    // A masked-out centroid must not discard the controlled lobe probe.
    auto material = std::make_shared<StaticMaterial>(*draw.material);
    material->alpha_mode = StaticAlphaMode::Opaque;
    sample.material = material;
    sample.normal = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    const Bounds bounds{{-1, -1, 0}, {1, 1, 0}};
    const auto view = bounds.Camera(0, 0);
    const auto response = [&](float angle) {
        StaticInspection rig;
        rig.light_color = {1, 1, 1};
        rig.light_direction = {-std::sin(angle), 0, -std::cos(angle)};
        const auto frame = renderer.Render(view, scene, &rig);
        constexpr auto center = static_cast<std::size_t>(kPixels / 2 * (kPixels + 1));
        if (!frame.coverage8[center])
            throw std::runtime_error("missing material sample");
        return Specular(rig, 4 * center);
    };
    return {{"specular_peak", response(0)}, {"specular_off_axis", response(glm::radians(60.f))}};
}

void Capture(const std::string& root,
             const std::string& project,
             const std::string& generation,
             const std::string& hash) {
    StaticScene scene;
    scene.Replace("part", StaticPrefab::Load(project, generation, hash), kStaticIdentity, 0);
    const auto snapshot = scene.Snapshot();
    if (snapshot->draws.empty())
        throw std::runtime_error("empty turntable");
    Bounds bounds;
    std::size_t indices = 0;
    for (const auto& draw : snapshot->draws) {
        bounds.Include(draw);
        indices += draw.mesh->indices.size();
    }
    StaticRenderer renderer(root, true);
    StaticInspection studio;
    studio.light_direction = {.35f, -.55f, -.75f};
    studio.light_color = {1, 1, 1};
    studio.sky_ambient = {.22f, .22f, .22f};
    auto dawn = Dawn();
    const auto coordinates = [](glm::dvec3 p) {
        return Json::array({p.x, p.y, p.z});
    };
    Json report{{"width", kPixels},
                {"triangles", indices / 3},
                {"bounds", {{"min", coordinates(bounds.low)}, {"max", coordinates(bounds.high)}}}};
    std::ofstream images;
    images.exceptions(std::ios::badbit | std::ios::failbit);
    images.open(std::filesystem::path(project) / "frames.rgb", std::ios::binary);
    for (auto* rig : {&studio, &dawn}) {
        const std::string name = rig == &studio ? "studio" : "dawn";
        report["rigs"][name] = {{"direction", rig->light_direction},
                                {"color", rig->light_color},
                                {"sky_ambient", rig->sky_ambient}};
        for (int elevation : {15, 45}) {
            for (int azimuth = 0; azimuth < 360; azimuth += 45) {
                const auto frame =
                    renderer.Render(bounds.Camera(azimuth, elevation), snapshot, rig);
                if (frame.index_count != indices)
                    throw std::runtime_error("incomplete static draw");
                report["renderer"] = frame.renderer;
                report["version"] = frame.version;
                auto metrics = Measure(frame, *rig, images);
                metrics["rig"] = name;
                metrics["elevation"] = elevation;
                metrics["azimuth"] = azimuth;
                report["frames"].push_back(metrics);
            }
        }
    }
    images.close();
    for (const auto& draw : snapshot->draws)
        if (!report["responses"].contains(draw.material_id))
            report["responses"][draw.material_id] = Finish(renderer, draw);
    std::ofstream output;
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output.open(std::filesystem::path(project) / "capture.json");
    output << report.dump();
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 5)
            throw std::invalid_argument(
                "expected RESOURCE_ROOT PROJECT GENERATION MANIFEST_SHA256");
        Capture(argv[1], argv[2], argv[3], argv[4]);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Kit turntable refused: " << error.what() << '\n';
        return 1;
    }
}
