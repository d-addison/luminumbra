#include "InstanceCullPass.h"

#include "../rhi/GraphicsDevice.h"
#include "LuminanceMeterPass.h"
#include "app/FrameAttribution.h"
#include "luminumbra_common/core/CaptureContentPaths.h"

#include <bit>
#include <cstring>
#include <sstream>

namespace Luminumbra::Rendering {

void InstanceCullPass::prewarm(const std::filesystem::path& root) {
    if (!prepare(root))
        return;
    for (auto& depth : m_depth) {
        depth.set_enabled(true);
        depth.prewarm(root);
    }
}

void InstanceCullPass::terrain(CullView& view,
                               const HizPyramidPass::Input& depth,
                               const std::filesystem::path& root,
                               u64 frame) {
    const bool consecutive =
        m_valid && frame == m_frame + 1 &&
        m_depth[m_latest].level_extent(0) == Hiz::Extent{depth.width, depth.height};
    m_latest = 1 - m_latest;
    auto& pass = m_depth[m_latest];
    pass.set_enabled(true);
    m_valid = pass.execute(depth, root) == HizPyramidPass::Status::Built;
    view.previous = m_projection;
    view.use_hiz = consecutive && m_valid;
    m_projection = view.current;
    m_frame = frame;
}

bool InstanceCullPass::prepare(const std::filesystem::path& root) {
    if (m_program)
        return true;
    const Client::Attribution::PhaseScope shader_phase(Client::Attribution::Phase::ShaderLoad);
    const Filesystem::ContentInput file(root / "res/shaders/instance_cull.comp");
    if (!file)
        return false;
    std::stringstream source;
    source << file.rdbuf();
    auto program = create_compute_program(source.str().c_str());
    using Rhi::Access;
    if (!program || !Rhi::prepare_compute(
                        program.handle(),
                        {.name = "instance_cull",
                         .samples = {{"u_priorDepth", Rhi::ViewDimension::Image2D, true},
                                     {"u_currentDepth", Rhi::ViewDimension::Image2D, true}},
                         .buffers = {{0, Access::Read, sizeof(CullView)},
                                     {1, Access::Read, sizeof(CullInstance)},
                                     {2, Access::Read, sizeof(CullGroup)},
                                     {3, Access::Read, sizeof(CullBin)},
                                     {4, Access::ReadWrite, sizeof(int)},
                                     {5, Access::Write, sizeof(Rhi::IndexedRange)},
                                     {6, Access::ReadWrite, sizeof(CullCounters) + sizeof(u32)}}}))
        return false;
    program.label("shader.instance_cull");
    m_program = std::move(program);
    return true;
}

bool InstanceCullPass::dispatch(const std::filesystem::path& root,
                                CullView view,
                                std::span<const CullInstance> items,
                                std::span<const CullGroup> groups,
                                std::span<const CullBin> bins,
                                std::span<const int> seed,
                                Rhi::TextureHandle prior,
                                Rhi::TextureHandle current) {
    using Rhi::BufferUsage;
    using Rhi::NextUse;
    static_assert(sizeof(Rhi::IndexedRange) == 20 && sizeof(int) == 4);
    m_count = 0;
    const auto slots = seed.empty() ? m_slots : seed.size();
    const auto total = m_layout.command_count(items, groups, bins, slots);
    if (!total || (view.use_hiz && (!prior || !current)) || !prepare(root))
        return false;

    const auto reserve = [](Rhi::StorageBuffer& buffer,
                            std::size_t& capacity,
                            std::size_t bytes,
                            const char* name,
                            BufferUsage usage) {
        if (capacity >= bytes)
            return true;
        const auto rounded = std::bit_ceil(bytes);
        if (!buffer.allocate(rounded, name, usage))
            return false;
        capacity = rounded;
        return true;
    };
    view.count = static_cast<u32>(items.size());
    if ((!m_view.handle() && !m_view.allocate(sizeof(view), "instance.view")) ||
        !reserve(
            m_items, m_item_capacity, items.size_bytes(), "instance.data", BufferUsage::Vertex) ||
        !reserve(m_groups,
                 m_group_capacity,
                 groups.size_bytes(),
                 "instance.groups",
                 BufferUsage::Storage) ||
        !reserve(m_commands,
                 m_command_capacity,
                 total * sizeof(Rhi::IndexedRange),
                 "instance.commands",
                 BufferUsage::Indirect))
        return false;
    if (bins.size() > m_bin_capacity) {
        const auto capacity = std::bit_ceil(bins.size());
        if (!m_bins.allocate(capacity * sizeof(CullBin), "instance.bins") ||
            !m_counts.allocate(sizeof(CullCounters) + capacity * sizeof(u32),
                               "instance.counts",
                               BufferUsage::Indirect))
            return false;
        m_bin_capacity = capacity;
    }
    if (!seed.empty()) {
        // A new cache may reuse every slot with a different entity.
        m_readback.shutdown();
        if (m_slots != slots) {
            if (!m_history.allocate(seed.size_bytes(), "instance.history"))
                return false;
            m_slots = slots;
        }
        if (!m_history.update(0, seed.size_bytes(), seed.data()))
            return false;
    }
    if (!m_view.update(0, sizeof(view), &view) ||
        !m_items.update(0, items.size_bytes(), items.data()) ||
        !m_groups.update(0, groups.size_bytes(), groups.data()) ||
        !m_bins.update(0, bins.size_bytes(), bins.data()))
        return false;
    m_ranges.assign(bins.begin(), bins.end());
    m_counts.clear();
    // Fixed-count multi-draw on drivers without indirect parameters must
    // see a zero-sized command for every unused slot, including after shrink.
    m_commands.clear();
    const Rhi::SampleView samples[]{{prior ? prior : current}, {current}};
    constexpr auto arguments = NextUse::Indirect | NextUse::CopySource;
    const Rhi::BufferView buffers[]{{m_view.handle()},
                                    {m_items.handle(), NextUse::Vertex},
                                    {m_groups.handle()},
                                    {m_bins.handle()},
                                    {m_history.handle(), NextUse::Storage | NextUse::CopySource},
                                    {m_commands.handle(), arguments},
                                    {m_counts.handle(), arguments}};
    if (!Rhi::current_device().graphics().dispatch({.program = m_program.handle(),
                                                    .x = (view.count + 63) / 64,
                                                    .samples = samples,
                                                    .buffers = buffers,
                                                    .exit = Rhi::ComputeExit::UnbindAll}))
        return false;
    m_count = view.count;
    return true;
}

Rhi::InstanceIndirect InstanceCullPass::indirect(u32 bin) const {
    if (!m_count || bin >= m_ranges.size())
        return {};
    const auto& range = m_ranges[bin];
    return {m_items.handle(),
            m_commands.handle(),
            m_counts.handle(),
            m_count,
            range.first,
            range.capacity,
            bin};
}

void InstanceCullPass::collect(std::span<int> snapshot, InstanceSubmissionStats& stats) {
    const void* data = nullptr;
    std::size_t bytes = 0;
    if (!m_readback.consume(&data, &bytes, &stats.source_frame) ||
        bytes != sizeof(CullCounters) + snapshot.size_bytes())
        return;
    std::memcpy(&stats.completed, data, sizeof(CullCounters));
    stats.has_readback = true;
    if (!snapshot.empty()) {
        const auto* levels = static_cast<const std::byte*>(data) + sizeof(CullCounters);
        std::memcpy(snapshot.data(), levels, snapshot.size_bytes());
    }
}

void InstanceCullPass::observe(u64 frame,
                               InstanceSubmissionStats& stats,
                               std::span<int> snapshot,
                               bool synchronous) {
    if (!m_count)
        return;
    if (synchronous) {
        m_readback.shutdown();
        stats.source_frame = frame;
        const auto bytes = std::as_writable_bytes(std::span(&stats.completed, 1));
        stats.has_readback =
            m_counts.read_capture(bytes) && (snapshot.empty() || history(snapshot));
        return;
    }
    collect(snapshot, stats);
    if (m_readback.ensure(sizeof(CullCounters) + snapshot.size_bytes()) && m_readback.begin()) {
        m_readback.copy_region(m_counts.handle(), 0, 0, sizeof(CullCounters));
        if (!snapshot.empty())
            m_readback.copy_region(
                m_history.handle(), 0, sizeof(CullCounters), snapshot.size_bytes());
        m_readback.submit(frame);
    }
}

bool InstanceCullPass::history(std::span<int> values) const {
    return values.size() == m_slots && m_history.read_capture(std::as_writable_bytes(values));
}

bool InstanceCullPass::readback(std::span<u32> counts,
                                std::span<Rhi::IndexedRange> commands) const {
    return m_count && counts.size() == 4 + m_ranges.size() &&
           commands.size() == m_ranges.back().first + m_ranges.back().capacity &&
           m_counts.read_capture(std::as_writable_bytes(counts)) &&
           m_commands.read_capture(std::as_writable_bytes(commands));
}

} // namespace Luminumbra::Rendering
