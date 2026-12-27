#pragma once

#include "SceneDraw.h"

#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace Luminumbra::Rendering {
struct RenderContext;
class GBufferDiagnosticAttachment;

namespace Rhi {

struct PlantVertex {
    Vec3 pos;
    Vec3 normal;
    Vec2 uv; // x selects a rigid branch or a swaying leaf
    Vec3 color;
};

// One disjoint range of the live suffix of the plant batch. Position updates
// always start from the original offsets, even after many graze/rest cycles.
struct PlantScale {
    u32 first, count;
    Vec3 root;
    float scale;
};

// One plant that is changing stage, in the same disjoint, increasing order as
// PlantScale. The point `i` of the plant reads the order at `order_first + i`
// and its start place at `start_first + i`. `kNoStart` grows the plant out of
// its root. See res/shaders/plant_grow.comp.
struct PlantGrow {
    static constexpr u32 kNoStart = 0xFFFFFFFFu;
    u32 first, count;
    Vec3 root;
    float scale;
    float progress;
    u32 order_first, start_first;
};

// The stores retain their high-water capacities across replacements.
// Only the current upload can supply a draw range.
class PlantDraw {
public:
    static constexpr HistoryClass history_class = HistoryClass::Foliage;

    PlantDraw();
    ~PlantDraw();
    void init_buffers();
    void destroy_buffers();
    void set_plants(std::span<const PlantVertex>,
                    std::span<const u32>,
                    u64 signature,
                    std::span<const Vec3> live_offsets = {});
    static constexpr std::size_t kMaxChanges = 256;
    [[nodiscard]] bool scale_plants(ProgramHandle, std::span<const PlantScale>, u64 signature);
    // Streams for the plants that are changing stage: one growth order per
    // point and, optionally, two 32-bit words per point for the start place.
    // Only plants that change stage have points here. A field at rest never
    // uploads them and never dispatches the kernel that reads them.
    [[nodiscard]] bool set_growth_streams(std::span<const float> order,
                                          std::span<const u32> start_words);
    // Bytes held by the growth streams and the records, zero for a field at rest.
    std::size_t growth_stream_bytes() const;
    // Frees both streams once no plant is changing, so a burst of changes does
    // not leave its high-water memory behind.
    void release_growth_streams();
    [[nodiscard]] bool grow_plants(ProgramHandle, std::span<const PlantGrow>);
    u64 signature() const {
        return signature_;
    }
    u32 index_count() const {
        return count_;
    }
    bool has_buffers() const {
        return storage_ != nullptr;
    }
    // Reads back the whole vertex store, including any tail beyond the current upload.
    std::vector<PlantVertex> read_vertex_store() const;
    std::optional<SceneDraw>
    prepare(const RenderContext&, ProgramHandle, std::optional<GBufferDiagnosticAttachment>&);

private:
    struct Storage;
    std::unique_ptr<Storage> storage_;
    u64 signature_ = 0;
    u32 count_ = 0;
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
