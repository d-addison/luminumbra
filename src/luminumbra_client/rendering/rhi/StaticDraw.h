#pragma once

#include "../DrawHistory.h"
#include "../RenderResourceHandles.h"

#include <memory>

namespace Luminumbra::Rendering {
class RenderView;
struct GBuffer;
struct StaticCallerState;
struct StaticDraw;
struct StaticDrawSnapshot;
struct StaticDrawStats;
struct StaticCasterGroup;
struct TexturePoolConfig;

namespace Rhi {

// Authored snapshots can contain opaque, masked and blended primitives together.
HistoryClass history_class(const StaticDraw& draw);

class StaticResources;
struct StaticBatch;
struct StaticPreparation;
struct StaticCasterBatch;
struct StaticGlass;

namespace Gl {
bool draw_static(const StaticBatch&);
void prepare_static_casters(const StaticPreparation&);
bool draw_static_casters(const StaticCasterBatch&);
bool valid_static_glass(const StaticGlass&);
void draw_static_glass(const StaticGlass&, ProgramHandle);
} // namespace Gl

// Immutable mesh, texture and sampler cache belonging to one pass/context.
// Only the adapter can publish, resolve or retire entries.
class StaticResources {
public:
    explicit StaticResources(ProgramHandle program);
    ~StaticResources();
    StaticResources(const StaticResources&) = delete;
    StaticResources& operator=(const StaticResources&) = delete;

    // Another backend keeps its own objects and finds them by this.
    auto identity() const {
        return std::weak_ptr<const Storage>(storage_);
    }

private:
    struct Storage;
    friend bool Gl::draw_static(const StaticBatch&);
    friend void Gl::prepare_static_casters(const StaticPreparation&);
    friend bool Gl::draw_static_casters(const StaticCasterBatch&);
    friend bool Gl::valid_static_glass(const StaticGlass&);
    friend void Gl::draw_static_glass(const StaticGlass&, ProgramHandle);
    friend struct StaticGlass;
    std::shared_ptr<Storage> storage_;
};

// References only the original pass and prepared generation. A resize or
// replacement can retire both without keeping any GL resources alive.
struct StaticGlass {
    static constexpr HistoryClass history_class = HistoryClass::Transparent;

    std::weak_ptr<const StaticResources::Storage> resources;
    std::weak_ptr<const StaticDrawSnapshot> snapshot;
    std::size_t draws = 0, indices = 0;
    void (*write_identity)(const StaticDraw&) = nullptr;
    explicit operator bool() const {
        return draws != 0;
    }
};

// The pass writes diagnostic identities at the original indexed submission.
// Both the callback and the ordered snapshot are borrowed for this call only.
class StaticIdentity {
public:
    template<class F>
    explicit StaticIdentity(const F& write)
        : data_(&write)
        , write_([](const void* data, const StaticDraw& draw) {
            (*static_cast<const F*>(data))(draw);
        }) {}
    void operator()(const StaticDraw& draw) const {
        write_(data_, draw);
    }

private:
    const void* data_;
    void (*write_)(const void*, const StaticDraw&);
};

// The same immutable inputs drive first use by a shadow or the camera.
struct StaticPreparation {
    StaticResources& resources;
    const RenderView& view;
    const std::shared_ptr<const StaticDrawSnapshot>& snapshot;
    const TexturePoolConfig& pool;
    StaticDrawStats& stats;
};

struct StaticBatch {
    static constexpr HistoryClass history_class = HistoryClass::Rigid;

    StaticResources& resources;
    ProgramHandle program;
    bool diagnostic;
    const RenderView& view;
    const GBuffer& target;
    const StaticCallerState* caller;
    const std::shared_ptr<const StaticDrawSnapshot>& snapshot;
    StaticIdentity write_identity;
    StaticDrawStats& stats;
    bool prepared = false; // Shadow preparation already planned this view and pool.
};

// One instanced sun-shadow draw. The caller prepares new equipment before the first
// cascade. No mesh or texture uploads are allowed inside the shadow pass.
struct StaticCasterBatch {
    HistoryClass history_class() const {
        return wind > 0.0f ? HistoryClass::Foliage : HistoryClass::Rigid;
    }

    StaticResources& resources;
    ProgramHandle program;
    const StaticCasterGroup& group;
    float wind; // Applies to meshes that carry wind weights.
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
