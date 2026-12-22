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
