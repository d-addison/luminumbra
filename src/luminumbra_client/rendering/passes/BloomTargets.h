#pragma once

#include "../RenderResourceRegistry.h"
#include "../rhi/DrawResources.h"

#include <algorithm>
#include <array>
#include <string>

namespace Luminumbra::Rendering {

// The return path needs its own images so the upsample can read both the
// previous blur and the same-scale downsample without texture feedback.
class BloomTargets {
public:
    struct Level {
        Rhi::TextureHandle color{};
        Rhi::TargetHandle target{};
        Rhi::Extent extent{};
    };

    void destroy(RenderResourceRegistry& registry) {
        for (auto& level : m_levels) {
            if (level.color)
                (void)registry.release(level.color); // also retires its dependent target
            level = {};
        }
        m_count = 0;
        m_quality = 0;
    }

    template<class Draw>
    Rhi::TextureHandle filter(RenderResourceRegistry& registry,
                              Rhi::TextureHandle scene,
                              Rhi::Extent size,
                              int quality,
                              const Draw& draw) {
        if (size.width != m_size.width || size.height != m_size.height || quality != m_quality) {
            if (m_count)
                destroy(registry);
            if (quality == 0 || !allocate(registry, size, quality))
                return {};
        }
        if (m_count == 0)
            return {};
        auto current = scene;
        for (std::size_t i = 0; i < m_count; ++i) {
            const auto& down = m_levels[i];
            if (!draw(down, current, scene, i == 0 ? 1 : 2))
                return {};
            current = down.color;
        }
        for (std::size_t i = m_count - 1; i > 0; --i) {
            const auto& up = m_levels[kMaxLevels + i - 1];
            if (!draw(up, current, m_levels[i - 1].color, 3))
                return {};
            current = up.color;
        }
        return current;
    }

private:
    static constexpr std::size_t kMaxLevels = 5;
    std::array<Level, 2 * kMaxLevels - 1> m_levels{};
    Rhi::Extent m_size{};
    std::size_t m_count = 0;
    int m_quality = 0;

    bool allocate(RenderResourceRegistry& registry, Rhi::Extent size, int quality) {
        const auto create = [&](std::size_t i, Rhi::Extent extent) {
            auto& level = m_levels[i];
            level.extent = extent;
            const std::string key = "post.bloom." + std::to_string(i);
            level.color = Rhi::create_color(registry,
                                            key.c_str(),
                                            extent,
                                            Rhi::ColorFormat::RGBA16,
                                            Rhi::Sampling::LinearClamp,
                                            key.c_str());
            if (level.color)
                level.target =
                    Rhi::create_color_target(registry, key.c_str(), key.c_str(), key.c_str());
            return static_cast<bool>(level.target);
        };
        m_size = size;
        const std::size_t limit = quality == 1 ? 3 : kMaxLevels;
        while (m_count < limit && (size.width > 1 || size.height > 1)) {
            size = {(size.width + 1) / 2, (size.height + 1) / 2};
            if (!create(m_count, size) ||
                (m_count && !create(kMaxLevels + m_count - 1, m_levels[m_count - 1].extent))) {
                destroy(registry);
                return false;
            }
            ++m_count;
        }
        m_quality = quality;
        return true;
    }
};

} // namespace Luminumbra::Rendering
