// The same indexed part, production shaders and camera for every texture path.

#include "luminumbra_common/authoring/StaticMeshFormat.h"
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/StaticRenderer.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {
using namespace Luminumbra::Rendering;
namespace fs = std::filesystem;

void Check(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}

std::shared_ptr<StaticMesh> Triangle(const fs::path& path) {
    auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = path.string();
    std::ifstream file(path, std::ios::binary);
    namespace A = Luminumbra::Authoring;
    A::LMeshHeader header{};
    file.read(reinterpret_cast<char*>(&header), sizeof(header));
    Check(file.good() && header.vertexCount == 3 && header.indexCount == 3, "Bad triangle");
    mesh->vertices.resize(3);
    mesh->indices.resize(3);
    file.read(reinterpret_cast<char*>(mesh->vertices.data()), 3 * sizeof(StaticVertex));
    file.read(reinterpret_cast<char*>(mesh->indices.data()), 3 * sizeof(std::uint32_t));
    A::LMeshMaterial material;
    Check(A::ReadLMeshMaterial(file, header.magic, material), "Bad fixture material");
    if (header.magic == A::kLMeshMagic) {
        A::LMeshMaps maps;
        file.read(reinterpret_cast<char*>(&maps), sizeof(maps));
        Check(maps.valid() && maps.material == 0 && maps.generated_level == 0 &&
                  maps.roles == (A::LMeshMaps::kBase | A::LMeshMaps::kEmissive),
              "Bad fixture maps");
    }
    Check(file.good() && file.peek() == std::char_traits<char>::eof(), "Bad fixture geometry");
    return mesh;
}

std::shared_ptr<StaticTexture>
LoadPng(const fs::path& path, StaticEncoding encoding, unsigned height) {
    std::ifstream file(path, std::ios::binary);
    file.seekg(17);
    auto texture = std::make_shared<StaticTexture>();
    texture->identity = path.string();
    texture->encoding = encoding;
    for (auto width = 64u; width; width >>= 1u) {
        std::vector<std::uint8_t> pixels(4 * width * height);
        file.read(reinterpret_cast<char*>(pixels.data()),
                  static_cast<std::streamsize>(pixels.size()));
        texture->mips.push_back({width, height, std::move(pixels)});
        height = std::max(1u, height / 2);
    }
    Check(file.good() && file.peek() == std::char_traits<char>::eof(), "Incomplete PNG reference");
    return texture;
}

StaticFrame DrawTriangle(StaticRenderer& renderer,
                         const fs::path& mesh,
                         const std::shared_ptr<StaticMaterial>& material,
                         const glm::dmat4& projection,
                         const StaticRenderOptions& options = {}) {
    auto scene = std::make_shared<StaticDrawSnapshot>();
    auto& draw = scene->draws.emplace_back();
    draw.key = {"part", "triangle", 0};
    draw.material = material;
    draw.mesh = Triangle(mesh);
    draw.normal = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    draw.model[12] = draw.model[13] = -.5;
    draw.model[14] = -2;
    RenderViewDescription view;
    view.width = view.height = 128;
    view.near_plane = .1;
    view.far_plane = 100;
    view.revision = 1;
    std::copy_n(glm::value_ptr(projection), 16, view.projection.begin());
    return renderer.Render(RenderView::Validate(view), scene, options);
}

using Formats = std::array<StaticStorage, 5>;
constexpr Formats kBasis{StaticStorage::Bc1,
                         StaticStorage::Bc7,
                         StaticStorage::Bc5,
                         StaticStorage::Bc7,
                         StaticStorage::Bc1};
constexpr Formats kDirect{StaticStorage::Bc7,
                          StaticStorage::Bc7,
                          StaticStorage::Bc5,
                          StaticStorage::Bc7,
                          StaticStorage::Bc7};
constexpr Formats kMask{StaticStorage::Bc7,
                        StaticStorage::Bc7,
                        StaticStorage::Bc5,
                        StaticStorage::Bc4,
                        StaticStorage::Bc7};
constexpr Formats kHdr{StaticStorage::Bc7,
                       StaticStorage::Bc7,
                       StaticStorage::Bc5,
                       StaticStorage::Bc7,
                       StaticStorage::Bc6h};

// Without formats the part samples the PNG reference maps.
StaticFrame Render(StaticRenderer& renderer,
                   const fs::path& root,
                   const std::string& name,
                   const Formats* formats,
                   bool fallback,
                   bool probeMask = false) {
    const auto mesh = root / (name + ".lmesh");
    auto material = std::make_shared<StaticMaterial>();
    material->identity = mesh.string() + (fallback ? "#fallback" : "");
    material->metallic = 0;
    material->emissive = {.6, .5, .4};
    if (formats) {
        renderer.LoadKitTextures(*material, mesh.string(), 0, fallback);
        const auto& maps = material->textures;
        Check(formats == &kMask || maps[1].texture == maps[3].texture, "ORM uploaded twice");
        for (std::size_t i = 0; i < formats->size(); ++i) {
            const auto storage = (*formats)[i];
            const auto cpu =
                storage == StaticStorage::Bc6h ? StaticStorage::Rgba16f : StaticStorage::Rgba8;
            Check(maps[i].texture && maps[i].texture->storage == (fallback ? cpu : storage),
                  "Unexpected transcode format");
            if (storage == StaticStorage::Bc6h || storage == StaticStorage::Bc4)
                Check(maps[i].texture->encoding == StaticEncoding::Linear, "Expected linear map");
        }
        if (!fallback) {
            // BC5's second BC4 block must encode normal Y, never opaque alpha.
            const auto& normal = maps[2].texture->mips.front().rgba8;
            Check(normal[8] < 180 && normal[9] < 180, "BC5 lost the green channel");
        }
    } else {
        constexpr auto maps = std::to_array<int>({0, 1, 2, 1, 3});
        for (std::size_t i = 0; i < maps.size(); ++i) {
            const auto path = root / (std::to_string(maps[i]) + ".ltex");
            const auto encoding = i == 0 || i == 4 ? StaticEncoding::Srgb : StaticEncoding::Linear;
            material->textures[i].texture = LoadPng(path, encoding, 32);
        }
    }
    if (probeMask) {
        // Sample the resident occlusion map through RGB emission to see all three channels.
        material->identity += "#mask-rgb";
        material->textures[4] = material->textures[3];
        material->emissive = {1, 1, 1};
    }
    const auto projection = glm::perspectiveRH_ZO(glm::radians(45.0), 1.0, 100.0, .1);
    StaticRenderOptions options;
    options.read_material_planes = probeMask || formats == &kHdr;
    return DrawTriangle(renderer, mesh, material, projection, options);
}

void CompareLinear(const StaticFrame& gpu, const StaticFrame& cpu, bool mask) {
    Check(gpu.coverage8 == cpu.coverage8 &&
              gpu.material.emissive_rgb.size() == 3 * gpu.coverage8.size() &&
              cpu.material.emissive_rgb.size() == gpu.material.emissive_rgb.size(),
          "Missing linear material pixels");
    std::array<float, 3> peak{};
    for (std::size_t i = 0; i < gpu.coverage8.size(); ++i) {
        if (!gpu.coverage8[i])
            continue;
        for (std::size_t c = 0; c < 3; ++c) {
            const float value = gpu.material.emissive_rgb[3 * i + c];
            // The CPU mask replicates R into RGB. RGTC1 returns (R, 0, 0, 1).
            const float expected = mask && c != 0 ? 0 : cpu.material.emissive_rgb[3 * i + c];
            const float tolerance = mask ? .01f : .002f * std::max(1.f, expected);
            Check(std::isfinite(expected) && std::abs(value - expected) <= tolerance,
                  mask ? "BC4 channel mismatch" : "BC6H linear emission mismatch");
            peak[c] = std::max(peak[c], value);
        }
    }
    if (mask)
        Check(peak[0] > .65f && peak[0] < .9f, "Missing BC4 mask gradient");
    else
        Check(peak[0] > 1 && peak[1] > 1 && peak[2] > 20, "Missing linear HDR sky or sun");
}

void Compare(const StaticFrame& reference, const StaticFrame& actual) {
    Check(actual.coverage8 == reference.coverage8 && actual.draw_count == 1 &&
              actual.uploaded_textures == 4,
          "Coverage or upload count mismatch");
    std::size_t total = 0, count = 0;
    int peak = 0;
    for (std::size_t i = 0; i < reference.coverage8.size(); ++i) {
        if (!reference.coverage8[i])
            continue;
        for (std::size_t c = 0; c < 3; ++c) {
            const auto delta = std::abs(reference.rgba8[4 * i + c] - actual.rgba8[4 * i + c]);
            total += static_cast<unsigned>(delta);
            peak = std::max(peak, delta);
            ++count;
        }
    }
    std::cout << actual.renderer << " covered RGB samples=" << count << " absolute error=" << total
              << " peak=" << peak << '\n';
    Check(count > 3000 && total <= count * 5 && peak <= 20, "KTX2 frame outside tolerance");
}

struct RoughnessLimits {
    int minimum, maximum; // Absolute G-buffer codes for both formats.
    double mean_error;
    int peak_error, step_error;
};

void CheckRoughness(StaticRenderer& renderer,
                    const fs::path& root,
                    const std::string& name,
                    int edge,
                    RoughnessLimits limits) {
    const auto mesh = root / (name + ".lmesh");
    // Project the unit triangle onto exactly edge pixels per axis.
    const auto half = 64.0 / edge;
    const auto projection = glm::orthoRH_ZO(-half, half, -half, half, 100.0, .1);
    StaticRenderOptions options;
    options.read_material_planes = true;
    const auto render = [&](bool compressed) {
        auto material = std::make_shared<StaticMaterial>();
        material->identity = mesh.string() + (compressed ? "#bc5" : "#png");
        material->roughness = .2;
        auto& normal =
            material->textures[static_cast<std::size_t>(StaticTextureRole::Normal)].texture;
        if (compressed) {
            renderer.LoadKitTextures(*material, mesh.string(), 0);
            Check(normal && normal->storage == StaticStorage::Bc5, "Expected direct BC5");
        } else {
            normal = LoadPng(root / (name + ".ltex"), StaticEncoding::Linear, 64);
        }
        return DrawTriangle(renderer, mesh, material, projection, options);
    };
    const auto png = render(false);
    const auto bc = render(true);
    const auto& coverage = png.coverage8;
    Check(png.draw_count == 1 && bc.draw_count == 1 && coverage == bc.coverage8 &&
              png.material.roughness.size() == coverage.size() &&
              bc.material.roughness.size() == coverage.size(),
          "Missing roughness plane or mismatched triangle coverage");

    // A step in the signed error exposes local banding at block boundaries
    // even if it affects too few pixels to move the mean absolute error.
    const auto code = [](const StaticFrame& frame, std::size_t i) {
        return static_cast<int>(std::lround(frame.material.roughness[i] * 255));
    };
    const auto error = [&](std::size_t i) {
        return code(bc, i) - code(png, i);
    };
    int low = 255, high = 0, peak = 0, step = 0;
    int count = 0, total = 0;
    const auto width = png.camera.width;
    for (std::size_t i = 0; i < coverage.size(); ++i) {
        if (!coverage[i])
            continue;
        low = std::min({low, code(png, i), code(bc, i)});
        high = std::max({high, code(png, i), code(bc, i)});
        const auto delta = error(i);
        total += std::abs(delta);
        peak = std::max(peak, std::abs(delta));
        if (i % width && coverage[i - 1])
            step = std::max(step, std::abs(delta - error(i - 1)));
        if (i >= width && coverage[i - width])
            step = std::max(step, std::abs(delta - error(i - width)));
        ++count;
    }
    Check(count >= edge * (edge - 1) / 2, "Insufficient roughness coverage");
    const auto mean = static_cast<double>(total) / count;
    std::cout << name << " edge=" << edge << " pixels=" << count << " roughness=" << low << ".."
              << high << " mean absolute error=" << mean << " peak=" << peak << " step=" << step
              << '\n';
    Check(low >= limits.minimum && high <= limits.maximum, "Unexpected specular AA widening");
    Check(mean <= limits.mean_error && peak <= limits.peak_error && step <= limits.step_error,
          "BC5 roughness outside PNG tolerance");
}
} // namespace

int main(int argc, char** argv) {
    try {
        Check(argc == 2, "Expected fixture directory");
        StaticRenderer renderer(KIT_SHADER_ROOT, true);
        const fs::path root = argv[1];
        // Integrity, BC format and binding role refusals at load.
        for (const auto& [name, expected] : std::to_array<std::pair<const char*, std::string_view>>(
                 {{"damaged", "SHA-256"},
                  {"mismatch", "BC format does not match map kind"},
                  {"role", "map kind does not match binding role"}})) {
            StaticMaterial refused;
            refused.identity = name;
            try {
                renderer.LoadKitTextures(
                    refused, (root / (std::string(name) + ".lmesh")).string(), 0);
                throw std::runtime_error("Accepted invalid kit texture");
            } catch (const std::runtime_error& error) {
                std::cout << name << ": " << error.what() << '\n';
                Check(std::string_view(error.what()).find(expected) != std::string_view::npos,
                      "Expected kit texture refusal");
            }
        }
        const auto reference = Render(renderer, root, "png", nullptr, false);
        StaticFrame gpuMask, gpuHdr;
        for (const bool fallback : {false, true}) {
            Compare(reference, Render(renderer, root, "basis", &kBasis, fallback));
            Compare(reference, Render(renderer, root, "producer", &kDirect, fallback));
            Compare(reference, Render(renderer, root, "bc", &kDirect, fallback));
            // A separate occlusion mask changes shading, so check coverage. The
            // other maps match the direct part's bytes, and a frame retires only
            // textures it did not use, so the mask is the one new upload.
            const auto mask = Render(renderer, root, "mask", &kMask, fallback);
            Check(mask.coverage8 == reference.coverage8 && mask.draw_count == 1 &&
                      mask.uploaded_textures == 1,
                  "Mask part coverage or upload count mismatch");
            auto probe = Render(renderer, root, "mask", &kMask, fallback, true);
            Check(probe.coverage8 == reference.coverage8 && probe.uploaded_textures == 0,
                  "Expected resident mask");
            auto hdr = Render(renderer, root, "hdr", &kHdr, fallback);
            Check(hdr.coverage8 == reference.coverage8 && hdr.draw_count == 1 &&
                      hdr.uploaded_textures == 1,
                  "HDR part coverage or upload count mismatch");
            if (fallback) {
                CompareLinear(gpuMask, probe, true);
                CompareLinear(gpuHdr, hdr, false);
            } else {
                gpuMask = std::move(probe);
                gpuHdr = std::move(hdr);
            }
        }
        // A constant normal preserves the authored 0.2 exactly (51/255).
        CheckRoughness(renderer, root, "flat", 64, {51, 51, 0, 0, 0});
        // Compare texel centers, bilinear magnification, and the first mip.
        // The mip also includes box vs. resize filter differences.
        CheckRoughness(renderer, root, "curved", 64, {51, 58, .6, 3, 4});
        CheckRoughness(renderer, root, "curved", 128, {51, 53, .25, 2, 2});
        CheckRoughness(renderer, root, "curved", 32, {51, 67, 1.5, 5, 8});
        // Alternating X and Y slopes give variance ~0.106, below the 0.2 cap.
        // The fourth root of (0.2^4 + variance) is about 146/255.
        CheckRoughness(renderer, root, "fine", 64, {145, 147, .5, 1, 1});
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
