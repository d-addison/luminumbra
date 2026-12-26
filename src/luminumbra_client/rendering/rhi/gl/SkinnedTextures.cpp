// Which image each set of a moving model gets: a layer in the shared arrays, or
// a page with its own size. A file that cannot be used never passes for a plain colour.
#include "../../kit/KitTexture.h"
#include "../PassResources.h"
#include "../SceneTextures.h"
#include "KitTexture.h"
#include "core/Log.h"
#include "luminumbra_common/core/CaptureContentPaths.h"

#include <algorithm>
#include <future>
#include <iterator>
#include <stdexcept>

namespace Luminumbra::Rendering::Rhi {
namespace {
constexpr auto kKinds =
    std::to_array({Kit::MapKind::Color, Kit::MapKind::Normal, Kit::MapKind::Orm});
constexpr auto kNames = std::to_array<const char*>({"albedo", "normal", "orm"});
constexpr std::size_t kReaders = 4; // At a time. Each holds one model in full size.

bool compressed(const std::filesystem::path& path) {
    return path.extension() == ".ktx2";
}

std::vector<std::uint8_t> read_bytes(const std::filesystem::path& path) {
    Filesystem::ContentInput input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("it cannot be opened");
    return {std::istreambuf_iterator<char>(input), {}};
}

// Magenta and near black, eight squares across.
std::vector<unsigned char> checker(int side) {
    std::vector<unsigned char> texels;
    for (int y = 0; y < side; ++y)
        for (int x = 0; x < side; ++x) {
            const bool bright = ((x * 8 / side) + (y * 8 / side)) % 2 == 0;
            for (const int value : {bright ? 255 : 20, bright ? 0 : 20, bright ? 220 : 20, 255})
                texels.push_back(static_cast<unsigned char>(value));
        }
    return texels;
}
} // namespace

StaticTexture SceneTextures::read_skinned_plate(const std::filesystem::path& path, bool color) {
    LtexCpuImage image;
    if (!load_ltex_cpu_image(path, image))
        throw std::runtime_error("it is missing or damaged");
    if (image.channels != 4)
        throw std::runtime_error("it has " + std::to_string(image.channels) +
                                 " channels instead of 4");
    StaticTexture texture;
    texture.encoding = color ? StaticEncoding::Srgb : StaticEncoding::Linear;
    auto from = image.bytes.begin();
    for (std::uint32_t level = 0; level < image.mip_count; ++level) {
        auto& mip = texture.mips.emplace_back();
        mip.width = std::max(1u, image.width >> level);
        mip.height = std::max(1u, image.height >> level);
        const auto next =
            from + static_cast<std::ptrdiff_t>(std::size_t{4} * mip.width * mip.height);
        mip.rgba8.assign(from, next);
        from = next;
    }
    return texture;
}

// Files are read here, on the render thread. Only the unpacking runs beside it.
std::array<std::future<StaticTexture>, 3>
SceneTextures::read_skinned_maps(const SkinnedTextureFiles& files) {
    const auto* device = PassResources::current();
    const bool blocks = device && device->block_compression();
    auto support =
        device ? Kit::TextureSupport{.bc5 = blocks, .bc7 = blocks} : Gl::KitTextureSupport();
    support.bc1 = false; // Colour keeps the quality of the file.
    std::array<std::future<StaticTexture>, 3> maps;
    const std::array paths{&files.albedo, &files.normal, &files.surface};
    for (std::size_t map = 0; map < maps.size(); ++map) {
        const auto& path = *paths[map];
        if (path.empty())
            continue;
        try {
            if (compressed(path)) {
                maps[map] = std::async(
                    std::launch::async,
                    [support, kind = kKinds[map]](const std::vector<std::uint8_t>& bytes) {
                        return Kit::Transcode(bytes, kind, support);
                    },
                    read_bytes(path));
                continue;
            }
            std::promise<StaticTexture> ready;
            maps[map] = ready.get_future();
            ready.set_value(read_skinned_plate(path, map == 0));
        } catch (...) {
            std::promise<StaticTexture> failed;
            maps[map] = failed.get_future();
            failed.set_exception(std::current_exception());
        }
    }
    return maps;
}

SkinnedPageStore::Maps
SceneTextures::finish_skinned_maps(const SkinnedTextureFiles& files,
                                   std::array<std::future<StaticTexture>, 3>& pending,
                                   bool shared,
                                   std::string& error) {
    SkinnedPageStore::Maps maps;
    const std::array paths{&files.albedo, &files.normal, &files.surface};
    for (std::size_t map = 0; map < maps.size(); ++map) {
        if (!pending[map].valid())
            continue;
        std::string reason;
        try {
            maps[map] = pending[map].get();
            if (!shared || maps[map].mips.front().width != kSkinnedTextureResolution ||
                maps[map].mips.front().height != kSkinnedTextureResolution)
                reason = SkinnedPageStore::problem(maps[map], map);
        } catch (const std::exception& e) {
            reason = e.what();
        }
        if (!reason.empty())
            error += (error.empty() ? "" : "; ") + std::string(kNames[map]) + " '" +
                     paths[map]->string() + "' cannot be used: " + reason;
    }
    if (error.empty() && files.albedo.empty() && !(files.normal.empty() && files.surface.empty()))
        error = "it names a normal or orm map but no albedo";
    return maps;
}

bool SceneTextures::load_skinned_texture_sets(const std::vector<SkinnedTextureFiles>& sets) {
    m_skinned_pages.clear();
    m_skinned_layers.clear();
    m_skinned_errors.clear();
    if (sets.empty())
        return false;
    struct Plate {
        std::array<std::vector<unsigned char>, 2> texels;
    };
    std::vector<Plate> plates;
    for (std::size_t first = 0; first < sets.size(); first += kReaders) {
        const auto end = std::min(first + kReaders, sets.size());
        std::vector<std::array<std::future<StaticTexture>, 3>> pending;
        for (auto i = first; i < end; ++i)
            pending.push_back(read_skinned_maps(sets[i]));
        for (auto i = first; i < end; ++i) {
            const auto& files = sets[i];
            const bool plain =
                files.surface.empty() && !compressed(files.albedo) && !compressed(files.normal);
            std::string error;
            auto maps = finish_skinned_maps(files, pending[i - first], plain, error);
            const auto plate_size = [](const StaticTexture& map) {
                return map.mips.empty() || map.mips.front().width == kSkinnedTextureResolution;
            };
            const auto set = static_cast<u32>(i);
            if (error.empty() && !(plain && plate_size(maps[0]) && plate_size(maps[1]))) {
                const auto reader = [files] {
                    auto again = read_skinned_maps(files);
                    std::string problem;
                    auto result = finish_skinned_maps(files, again, false, problem);
                    if (!problem.empty())
                        throw std::runtime_error(problem);
                    return result;
                };
                if (m_skinned_pages.add(set, std::move(maps), reader)) {
                    m_skinned_layers.push_back(-1);
                    continue;
                }
                maps = {};
                error = "the graphics card refused its textures";
            }
            m_skinned_layers.push_back(static_cast<int>(plates.size()));
            auto& plate = plates.emplace_back();
            if (error.empty()) {
                for (std::size_t map = 0; map < plate.texels.size(); ++map)
                    if (!maps[map].mips.empty())
                        plate.texels[map] = std::move(maps[map].mips.front().rgba8);
                continue;
            }
            plate.texels[0] = checker(kSkinnedTextureResolution);
            LUMINUMBRA_CORE_ERROR("Moving model texture set {} is drawn as a magenta checker: {}. "
                                  "Textures are .ktx2 or RGBA .ltex, square, with all mip levels, "
                                  "up to {} pixels a side.",
                                  i,
                                  error,
                                  kSkinnedPageMaxSide);
            m_skinned_errors.push_back(std::move(error));
        }
    }
    init_skinned_texture_array(static_cast<int>(plates.size()));
    if (skinned_albedo_layer() < 0) {
        return false;
    }
    bool written = true;
    u32 layer = 0;
    for (const auto& plate : plates) {
        for (std::size_t map = 0; map < plate.texels.size(); ++map) {
            const auto& pixels = plate.texels[map];
            if (!pixels.empty()) {
                written &= write_skinned_layer(pixels.data(), layer, map == 1);
            }
        }
        ++layer;
    }
    written &= finish_skinned_textures();
    LUMINUMBRA_CORE_INFO("Moving model textures: {} shared sets, {} with their own size "
                         "({:.1f} MiB on the card, {:.1f} MiB waiting), {} not usable.",
                         plates.size() - m_skinned_errors.size(),
                         sets.size() - plates.size(),
                         static_cast<double>(m_skinned_pages.bytes()) / double{kTextureMiB},
                         static_cast<double>(m_skinned_pages.kept_bytes()) / double{kTextureMiB},
                         m_skinned_errors.size());
    return written && m_skinned_errors.empty();
}

int SceneTextures::skinned_set_layer(u32 set) const {
    if (set < m_skinned_layers.size())
        return m_skinned_layers[set];
    return skinned_albedo_layer() < 0 ? -1 : static_cast<int>(set);
}

} // namespace Luminumbra::Rendering::Rhi
