#pragma once

#include "../RenderResourceHandles.h"
#include "../SkinnedPages.h"

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <luminumbra/rendering/StaticScene.h>
#include <optional>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {
class RenderResourceRegistry;
}
namespace Luminumbra::Rendering::Rhi {

// What a draw samples in place of the shared array. A model without a map has no image there.
struct SkinnedPageView {
    std::array<TextureHandle, 3> maps{}; // Base colour, normal, surface.
    std::uint32_t side = 0;
};

// The textures of moving models that have their own size. The compressed levels wait in main
// memory, and only the size that a model needs on the screen is on the card. Render thread only.
class SkinnedPageStore {
public:
    using Maps = std::array<StaticTexture, 3>;
    // Reads the maps of a page again, after the tier allows more than was kept.
    using Reader = std::function<Maps()>;

    explicit SkinnedPageStore(RenderResourceRegistry& registry)
        : registry_(registry) {}
    ~SkinnedPageStore() {
        clear();
    }
    SkinnedPageStore(const SkinnedPageStore&) = delete;
    SkinnedPageStore& operator=(const SkinnedPageStore&) = delete;

    // Empty when the maps can be used, or else the reason and the limits.
    static std::string problem(const StaticTexture& texture, std::size_t map);

    // Puts the smallest size on the card at once. False if the card refused it.
    bool add(std::uint32_t set, Maps maps, Reader reader);
    void clear();
    void configure(const SkinnedPageLimit& limit);
    // A model with this set covers so many pixels in height. The largest one of a frame counts.
    void request(std::uint32_t set, float pixels);
    // Once for each frame, before the draws: chooses the sizes and writes a bounded part.
    void update();

    const SkinnedPageView* view(std::uint32_t set) const;
    std::uint64_t bytes() const {
        return allocated_;
    }
    // What the pages may take on this tier when all models are close.
    std::uint64_t reserve() const;
    // Levels in main memory.
    std::uint64_t kept_bytes() const;
    // Written in the last update.
    std::uint64_t uploaded() const {
        return uploaded_;
    }
    const SkinnedPageLimit& limit() const {
        return limit_;
    }

private:
    struct Image {
        TextureHandle handle;
        std::uint32_t name = 0; // OpenGL only. The ledger borrows the address.
    };
    struct Copy { // One size of a page on the card.
        std::array<Image, 3> images;
        std::uint32_t side = 0;
        std::uint64_t bytes = 0;
    };
    struct Page {
        std::uint32_t set = 0;
        Maps maps;
        Reader reader;
        Copy floor;
        std::array<Copy, 2> detail; // The one in use, and the one that is being written.
        std::size_t active = 0;
        SkinnedPageView view;
        SkinnedPageDemand demand;
        float requested = 0;
        std::uint64_t changed = 0;
    };
    struct Upload {
        std::size_t page = 0;
        std::size_t map = 0, level = 0;
        std::uint32_t row = 0;
    };

    bool create(Page& page, Copy& copy, std::uint32_t side, const char* part);
    void release(Copy& copy);
    // Writes at most `allowance` bytes and takes them off it. True when the copy is complete,
    // and nothing if the card refused.
    std::optional<bool>
    write(const Page& page, const Copy& copy, Upload& at, std::uint64_t& allowance);
    void show(Page& page);
    void drop(Page& page);
    void begin(const std::vector<std::uint32_t>& sides);
    void trim(Page& page) const;

    RenderResourceRegistry& registry_;
    std::deque<Page> pages_; // Addresses stay.
    SkinnedPageLimit limit_;
    std::optional<Upload> upload_;
    std::uint64_t allocated_ = 0, uploaded_ = 0, frame_ = 0;
};

} // namespace Luminumbra::Rendering::Rhi
