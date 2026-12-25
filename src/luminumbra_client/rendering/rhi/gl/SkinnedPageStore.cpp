#include "../SkinnedPageStore.h"

#include "../../RenderResourceRegistry.h"
#include "../PassResources.h"
#include "KitTexture.h"
#include "LegacyLabels.h"
#include "LegacyResources.h"
#include "Resources.h"
#include "core/Log.h"

#include <algorithm>
#include <array>
#include <bit>
#include <exception>
#include <glad/glad.h>
#include <limits>
#include <span>
#include <utility>

namespace Luminumbra::Rendering::Rhi {
namespace {
constexpr auto kMaps = std::to_array<const char*>({"albedo", "normal", "surface"});
// Frames before a page may grow again, so two models never trade places all the time.
constexpr std::uint64_t kGrowDelay = 60;

StorageFormat format_of(const StaticTexture& texture) {
    return texture.storage == StaticStorage::Bc7      ? StorageFormat::BC7Unorm
           : texture.storage == StaticStorage::Bc5    ? StorageFormat::BC5Unorm
           : texture.encoding == StaticEncoding::Srgb ? StorageFormat::RGBA8Srgb
                                                      : StorageFormat::RGBA8Unorm;
}

std::uint32_t side_of(const StaticTexture& texture) {
    return texture.mips.empty() ? 0 : texture.mips.front().width;
}

// The levels of a map in a copy whose largest map has this side.
std::span<const StaticMip> levels(const StaticTexture& texture, std::uint32_t side) {
    const auto first = std::ranges::find_if(
        texture.mips, [side](const StaticMip& mip) { return mip.width <= side; });
    return {first, texture.mips.end()};
}

std::uint64_t byte_count(std::span<const StaticMip> mips) {
    std::uint64_t bytes = 0;
    for (const auto& mip : mips)
        bytes += mip.rgba8.size();
    return bytes;
}

TextureHandle create_gl(RenderResourceRegistry& registry,
                        const std::string& key,
                        std::uint32_t& name,
                        const LayeredImage& image) {
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &name);
    Gl::label_gl_object(GL_TEXTURE, name, key.c_str());
    const auto side = static_cast<GLsizei>(image.side);
    glTextureStorage3D(name,
                       static_cast<GLsizei>(image.levels),
                       image.srgb_blocks && image.format == StorageFormat::BC7Unorm
                           ? GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM
                           : Gl::native_format(image.format).storage,
                       side,
                       side,
                       1);
    glTextureParameteri(name, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTextureParameteri(name, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTextureParameteri(name, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTextureParameteri(name, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    if (const float samples = Gl::query_max_texture_anisotropy(8.0f); samples > 1.0f)
        glTextureParameterf(name, GL_TEXTURE_MAX_ANISOTROPY, samples);
    TextureDesc desc;
    desc.width = desc.height = image.side;
    desc.layers = 1;
    desc.format = image.format;
    registry.track_texture_allocation(key, name, desc, image.levels);
    return Gl::Resources::import_texture(registry, key, name, ViewDimension::Array2D);
}

void write_gl(std::uint32_t name,
              StorageFormat format,
              bool srgb,
              std::uint32_t level,
              std::uint32_t side,
              std::uint32_t first,
              std::uint32_t rows,
              std::span<const std::uint8_t> bytes) {
    const auto at = [](auto value) {
        return static_cast<GLint>(value);
    };
    if (block_compressed(format))
        glCompressedTextureSubImage3D(name,
                                      at(level),
                                      0,
                                      at(first),
                                      0,
                                      at(side),
                                      at(rows),
                                      1,
                                      srgb ? GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM
                                           : Gl::native_format(format).storage,
                                      at(bytes.size()),
                                      bytes.data());
    else
        glTextureSubImage3D(name,
                            at(level),
                            0,
                            at(first),
                            0,
                            at(side),
                            at(rows),
                            1,
                            GL_RGBA,
                            GL_UNSIGNED_BYTE,
                            bytes.data());
}
} // namespace

std::string SkinnedPageStore::problem(const StaticTexture& texture, std::size_t map) {
    const auto side = side_of(texture);
    const auto size = [&] {
        return std::to_string(side) + "x" +
               std::to_string(texture.mips.empty() ? 0 : texture.mips.front().height);
    };
    if (!side || side != texture.mips.front().height || !std::has_single_bit(side) || side < 4 ||
        side > kSkinnedPageMaxSide)
        return "it is " + size() + ", and the game takes squares of 4 to " +
               std::to_string(kSkinnedPageMaxSide) + " pixels with a power of two as the side";
    if (texture.mips.size() != static_cast<std::size_t>(std::bit_width(side)))
        return "it has " + std::to_string(texture.mips.size()) + " mip levels, and " + size() +
               " needs " + std::to_string(std::bit_width(side));
    const bool stored = texture.storage == StaticStorage::Rgba8 ||
                        texture.storage == StaticStorage::Bc7 ||
                        (texture.storage == StaticStorage::Bc5 && map == 1);
    if (!stored || (texture.encoding == StaticEncoding::Srgb) != (map == 0))
        return std::string("its format does not fit a ") + kMaps[map] + " map";
    const bool blocks = texture.storage != StaticStorage::Rgba8;
    for (std::size_t level = 0; level < texture.mips.size(); ++level) {
        const auto& mip = texture.mips[level];
        const std::size_t edge = std::max(side >> level, 1u), across = (edge + 3) / 4;
        if (mip.width != edge || mip.height != edge ||
            mip.rgba8.size() != (blocks ? across * across * 16 : edge * edge * 4))
            return "mip level " + std::to_string(level) + " is damaged";
    }
    return {};
}

bool SkinnedPageStore::create(Page& page, Copy& copy, std::uint32_t side, const char* part) {
    auto* device = PassResources::current();
    copy.side = side;
    for (std::size_t map = 0; map < kMaps.size(); ++map) {
        const auto& texture = page.maps[map];
        const auto mips = levels(texture, side);
        if (mips.empty())
            continue;
        const auto key =
            "skinned_page" + std::to_string(page.set) + "_" + part + "_" + kMaps[map];
        const LayeredImage image{.side = mips.front().width,
                                 .levels = static_cast<u32>(mips.size()),
                                 .format = format_of(texture),
                                 .srgb_blocks = map == 0};
        auto& made = copy.images[map];
        made.handle = device ? registry_.create_layers(*device, key, image, key.c_str())
                             : create_gl(registry_, key, made.name, image);
        if (!made.handle) {
            release(copy);
            return false;
        }
        const auto bytes = byte_count(mips);
        copy.bytes += bytes;
        allocated_ += bytes;
    }
    return true;
}

void SkinnedPageStore::release(Copy& copy) {
    for (auto& image : copy.images) {
        if (image.name)
            Gl::Resources::destroy_tracked_texture(registry_, image.name);
        else if (image.handle)
            (void)registry_.release(image.handle);
    }
    allocated_ -= copy.bytes;
    copy = {};
}

std::optional<bool> SkinnedPageStore::write(const Page& page,
                                            const Copy& copy,
                                            Upload& at,
                                            std::uint64_t& allowance) {
    std::optional<Gl::TextureUnpack> unpack;
    if (copy.images[0].name)
        unpack.emplace();
    while (at.map < kMaps.size()) {
        const auto& texture = page.maps[at.map];
        const auto mips = levels(texture, copy.side);
        if (at.level >= mips.size()) {
            ++at.map;
            at.level = 0;
            continue;
        }
        const auto& mip = mips[at.level];
        const auto format = format_of(texture);
        const std::uint32_t block = block_compressed(format) ? 4 : 1;
        const std::uint32_t lines = (mip.height + block - 1) / block;
        const std::size_t pitch = mip.rgba8.size() / lines;
        // At least one row, or an allowance below a row would never end.
        const auto count = static_cast<std::uint32_t>(
            std::clamp<std::uint64_t>(allowance / pitch, 1, lines - at.row / block));
        const auto bytes = std::span(mip.rgba8).subspan(at.row / block * pitch, count * pitch);
        const auto& image = copy.images[at.map];
        const auto level = static_cast<std::uint32_t>(at.level);
        if (image.name) {
            write_gl(image.name,
                     format,
                     at.map == 0,
                     level,
                     mip.width,
                     at.row,
                     std::min(count * block, mip.height - at.row),
                     bytes);
        } else {
            auto* device = PassResources::owner(image.handle);
            if (!device || !device->write_rows(image.handle, level, at.row, std::as_bytes(bytes)))
                return std::nullopt;
        }
        uploaded_ += bytes.size();
        at.row += count * block;
        if (at.row >= mip.height) {
            at.row = 0;
            ++at.level;
        }
        if (allowance <= bytes.size()) {
            allowance = 0;
            return at.map + 1 == kMaps.size() && at.level >= mips.size();
        }
        allowance -= bytes.size();
    }
    return true;
}

void SkinnedPageStore::show(Page& page) {
    const auto& detail = page.detail[page.active];
    const auto& copy = detail.side ? detail : page.floor;
    for (std::size_t map = 0; map < kMaps.size(); ++map)
        page.view.maps[map] = copy.images[map].handle;
    page.view.side = page.demand.resident = copy.side;
    page.changed = frame_;
}

void SkinnedPageStore::drop(Page& page) {
    release(page.detail[page.active]);
    show(page);
}

void SkinnedPageStore::trim(Page& page) const {
    const auto keep = std::max(limit_.side, kSkinnedPageFloor);
    for (auto& map : page.maps) {
        const auto kept = levels(map, keep);
        map.mips.erase(map.mips.begin(),
                       map.mips.end() - static_cast<std::ptrdiff_t>(kept.size()));
        map.mips.shrink_to_fit();
    }
}

bool SkinnedPageStore::add(std::uint32_t set, Maps maps, Reader reader) {
    auto& page = pages_.emplace_back();
    page.set = set;
    page.maps = std::move(maps);
    page.reader = std::move(reader);
    for (const auto& map : page.maps)
        page.demand.authored = std::max(page.demand.authored, side_of(map));
    for (std::size_t power = 0; power < page.demand.bytes.size(); ++power)
        for (const auto& map : page.maps)
            page.demand.bytes[power] += byte_count(levels(map, 1u << power));
    trim(page);
    Upload at;
    auto all = std::numeric_limits<std::uint64_t>::max(); // The floor is small.
    if (!create(page, page.floor, page.demand.floor(), "floor") ||
        !write(page, page.floor, at, all).value_or(false)) {
        release(page.floor);
        pages_.pop_back();
        return false;
    }
    show(page);
    page.changed = 0;
    return true;
}

void SkinnedPageStore::clear() {
    for (auto& page : pages_) {
        release(page.floor);
        for (auto& copy : page.detail)
            release(copy);
    }
    pages_.clear();
    upload_.reset();
}

void SkinnedPageStore::configure(const SkinnedPageLimit& limit) {
    if (limit == limit_)
        return;
    const bool more = limit.side > limit_.side;
    limit_ = limit;
    if (upload_) { // It reads the levels that change below.
        auto& page = pages_[upload_->page];
        release(page.detail[1 - page.active]);
        upload_.reset();
    }
    for (auto& page : pages_) {
        if (more && page.demand.authored > side_of(page.maps[0]) && page.reader) {
            try {
                page.maps = page.reader();
            } catch (const std::exception& e) {
                LUMINUMBRA_CORE_ERROR(
                    "Textures of moving model {} could not be read again: {}", page.set, e.what());
                page.reader = nullptr; // It keeps the levels that it has.
            }
        }
        trim(page);
        if (page.demand.resident > std::max(limit.side, page.floor.side))
            drop(page);
    }
}

void SkinnedPageStore::request(std::uint32_t set, float pixels) {
    for (auto& page : pages_)
        if (page.set == set)
            page.requested = std::max(page.requested, pixels);
}

const SkinnedPageView* SkinnedPageStore::view(std::uint32_t set) const {
    for (const auto& page : pages_)
        if (page.set == set)
            return &page.view;
    return nullptr;
}

std::uint64_t SkinnedPageStore::reserve() const {
    std::uint64_t bytes = 0;
    for (const auto& page : pages_)
        bytes += page.demand.cost(std::max(page.demand.floor(),
                                           std::min(page.demand.authored, limit_.side)));
    return std::max(std::min(bytes, limit_.budget), allocated_);
}

std::uint64_t SkinnedPageStore::kept_bytes() const {
    std::uint64_t bytes = 0;
    for (const auto& page : pages_)
        for (const auto& map : page.maps)
            bytes += byte_count(map.mips);
    return bytes;
}

// Starts at most one new copy. The old one stays in use until the new one is complete, and both
// count against the budget.
void SkinnedPageStore::begin(const std::vector<std::uint32_t>& sides) {
    for (std::size_t i = 0; i < pages_.size(); ++i)
        if (pages_[i].demand.resident > sides[i] && sides[i] <= pages_[i].floor.side)
            drop(pages_[i]);
    std::optional<std::size_t> next;
    for (std::size_t i = 0; i < pages_.size(); ++i) {
        const auto& page = pages_[i];
        const bool grows = sides[i] > page.demand.resident;
        const bool waits = page.changed && frame_ - page.changed < kGrowDelay;
        if (sides[i] == page.demand.resident || (grows && waits))
            continue;
        if (!next || page.demand.pixels > pages_[*next].demand.pixels)
            next = i;
    }
    if (!next)
        return;
    auto& page = pages_[*next];
    const auto side = sides[*next];
    // Levels that could not be read again are not there to be written.
    if (std::ranges::none_of(page.maps, [&](const auto& map) { return side_of(map) >= side; }))
        return;
    const auto need = page.demand.at(side);
    const auto fits = [&] {
        return allocated_ + need <= limit_.budget;
    };
    if (!fits() && page.detail[page.active].side)
        drop(page);
    for (std::size_t i = 0; !fits() && i < pages_.size(); ++i)
        if (pages_[i].demand.resident > sides[i])
            drop(pages_[i]);
    if (!fits())
        return;
    if (create(page, page.detail[1 - page.active], side, page.active ? "a" : "b")) {
        upload_ = Upload{.page = *next};
        return;
    }
    LUMINUMBRA_CORE_ERROR("The graphics card has no room for a {0}x{0} texture of moving model {1}.",
                          side,
                          page.set);
    page.changed = frame_;
}

void SkinnedPageStore::update() {
    ++frame_;
    uploaded_ = 0;
    if (pages_.empty())
        return;
    std::vector<SkinnedPageDemand> demands;
    for (auto& page : pages_) {
        if (page.requested > 0) {
            page.demand.pixels = page.requested;
            page.demand.idle = 0;
        } else if (page.demand.idle < kSkinnedPageIdle) {
            ++page.demand.idle;
        }
        page.requested = 0;
        demands.push_back(page.demand);
    }
    const auto sides = PlanSkinnedPages(demands, limit_);
    if (upload_) {
        auto& page = pages_[upload_->page];
        auto& copy = page.detail[1 - page.active];
        if (sides[upload_->page] < copy.side) { // Nobody needs it any more.
            release(copy);
            upload_.reset();
        }
    }
    if (!upload_)
        begin(sides);
    if (!upload_)
        return;
    auto& page = pages_[upload_->page];
    auto& copy = page.detail[1 - page.active];
    auto allowance = kSkinnedPageUpload;
    const auto done = write(page, copy, *upload_, allowance);
    if (done == false)
        return;
    upload_.reset();
    if (!done) {
        LUMINUMBRA_CORE_ERROR("The graphics card refused a {0}x{0} texture of moving model {1}.",
                              copy.side,
                              page.set);
        release(copy);
        page.changed = frame_;
        return;
    }
    release(page.detail[page.active]);
    page.active = 1 - page.active;
    show(page);
}

} // namespace Luminumbra::Rendering::Rhi
