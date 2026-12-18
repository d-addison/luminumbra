// The same indexed part, production shaders and camera for both texture paths.

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/StaticRenderer.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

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
    file.seekg(28); // Fixed three-vertex LMSH fixture.
    mesh->vertices.resize(3);
    mesh->indices.resize(3);
    file.read(reinterpret_cast<char*>(mesh->vertices.data()), 3 * sizeof(StaticVertex));
    file.read(reinterpret_cast<char*>(mesh->indices.data()), 3 * sizeof(std::uint32_t));
    Check(file.good() && file.peek() == std::char_traits<char>::eof(), "Bad fixture geometry");
    return mesh;
}

void LoadPng(StaticMaterial& material, const fs::path& root) {
    constexpr auto maps = std::to_array<int>({0, 1, 2, 1, 3});
    for (std::size_t i = 0; i < maps.size(); ++i) {
        const auto path = root / (std::to_string(maps[i]) + ".ltex");
        std::ifstream file(path, std::ios::binary);
        file.seekg(17);
        auto texture = std::make_shared<StaticTexture>();
        texture->identity = path.string();
        texture->encoding = i == 0 || i == 4 ? StaticEncoding::Srgb : StaticEncoding::Linear;
        for (auto width = 64u; width; width >>= 1u) {
            const auto height = std::max(1u, width / 2);
            std::vector<std::uint8_t> pixels(4 * width * height);
            file.read(reinterpret_cast<char*>(pixels.data()),
                      static_cast<std::streamsize>(pixels.size()));
            texture->mips.push_back({width, height, std::move(pixels)});
        }
        Check(file.good() && file.peek() == std::char_traits<char>::eof(),
              "Incomplete PNG reference");
        material.textures[i].texture = std::move(texture);
    }
}

StaticFrame Render(StaticRenderer& renderer, const fs::path& root, bool basis, bool fallback) {
    const auto mesh = root / (basis ? "basis.lmesh" : "png.lmesh");
    auto material = std::make_shared<StaticMaterial>();
    material->identity = fallback ? "fallback" : mesh.string();
    material->metallic = 0;
    material->emissive = {.6, .5, .4};
    if (basis) {
        renderer.LoadKitTextures(*material, mesh.string(), 0, fallback);
        const auto& maps = material->textures;
        Check(maps[1].texture == maps[3].texture, "ORM uploaded twice");
        constexpr auto formats = std::to_array<StaticStorage>({StaticStorage::Bc1,
                                                               StaticStorage::Bc7,
                                                               StaticStorage::Bc5,
                                                               StaticStorage::Bc7,
                                                               StaticStorage::Bc1});
        for (std::size_t i = 0; i < formats.size(); ++i)
            Check(maps[i].texture &&
                      maps[i].texture->storage == (fallback ? StaticStorage::Rgba8 : formats[i]),
                  "Unexpected transcode format");
        if (!fallback) {
            // BC5's second BC4 block must encode normal Y, never opaque alpha.
            const auto& normal = maps[2].texture->mips.front().rgba8;
            Check(normal[8] < 180 && normal[9] < 180, "BC5 lost the green channel");
        }
    } else {
        LoadPng(*material, root);
    }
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
    const auto projection = glm::perspectiveRH_ZO(glm::radians(45.0), 1.0, 100.0, .1);
    std::copy_n(glm::value_ptr(projection), 16, view.projection.begin());
    return renderer.Render(RenderView::Validate(view), scene);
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
} // namespace

int main(int argc, char** argv) {
    try {
        Check(argc == 2, "Expected fixture directory");
        StaticRenderer renderer(KIT_SHADER_ROOT, true);
        StaticMaterial damaged;
        damaged.identity = "damaged";
        try {
            renderer.LoadKitTextures(damaged, (fs::path(argv[1]) / "damaged.lmesh").string(), 0);
            throw std::runtime_error("Accepted damaged kit texture");
        } catch (const std::runtime_error& error) {
            Check(std::string_view(error.what()).find("SHA-256") != std::string_view::npos,
                  "Expected kit texture integrity refusal");
        }
        const auto reference = Render(renderer, argv[1], false, false);
        Compare(reference, Render(renderer, argv[1], true, false));
        Compare(reference, Render(renderer, argv[1], true, true));
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
