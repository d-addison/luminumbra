#pragma once

#include "../InstanceCulling.h"
#include "../rhi/AsyncReadbackRing.h"
#include "../rhi/GBufferDraw.h"
#include "../rhi/SceneDraw.h"
#include "HizPyramidPass.h"

#include <span>
#include <vector>

namespace Luminumbra::Rendering {

class InstanceCullPass {
public:
    void prewarm(const std::filesystem::path& root);
    // Only terrain has written depth at this point. Keep the matrix paired
    // with the actual history texture, including render jitter.
    void terrain(CullView& view,
                 const HizPyramidPass::Input& depth,
                 const std::filesystem::path& root,
                 u64 frame);

    bool dispatch(const std::filesystem::path& root,
                  CullView view,
                  std::span<const CullInstance> items,
                  std::span<const CullGroup> groups,
                  std::span<const CullBin> bins,
                  std::span<const int> seed,
                  Rhi::TextureHandle prior,
                  Rhi::TextureHandle current);

    Rhi::InstanceIndirect indirect(u32 bin) const;
    void collect(std::span<int> snapshot, InstanceSubmissionStats& stats);
    void observe(u64 frame,
                 InstanceSubmissionStats& stats,
                 std::span<int> snapshot,
                 bool synchronous);
    bool history(std::span<int> values) const;
    bool readback(std::span<u32> counts, std::span<Rhi::IndexedRange> commands) const;

    Rhi::TextureHandle prior_depth() const {
        return m_depth[1 - m_latest].pyramid_texture();
    }
    Rhi::TextureHandle current_depth() const {
        return m_depth[m_latest].pyramid_texture();
    }

private:
    bool prepare(const std::filesystem::path& root);
    CullLayout m_layout;
    Rhi::Program m_program{};
    Rhi::StorageBuffer m_view, m_items, m_groups, m_bins, m_history, m_commands, m_counts;
    std::size_t m_item_capacity = 0, m_group_capacity = 0, m_bin_capacity = 0;
    std::size_t m_command_capacity = 0, m_slots = 0;
    u32 m_count = 0;
    std::vector<CullBin> m_ranges;
    Rhi::AsyncReadbackRing m_readback;
    std::array<HizPyramidPass, 2> m_depth;
    std::size_t m_latest = 0;
    bool m_valid = false;
    u64 m_frame = 0;
    glm::mat4 m_projection{1.f};
};

} // namespace Luminumbra::Rendering
