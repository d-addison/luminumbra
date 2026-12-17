#pragma once

#include "../RenderResourceHandles.h"

#include <memory>

namespace Luminumbra::Rendering {
class RenderView;
struct GBuffer;
struct StaticCallerState;
struct StaticDraw;
struct StaticDrawSnapshot;
struct StaticDrawStats;

namespace Rhi {

struct StaticBatch;
namespace Gl {
bool draw_static(const StaticBatch&);
}

// Immutable mesh, texture and sampler cache belonging to one pass/context.
// Only the adapter can publish, resolve or retire entries.
class StaticResources {
public:
    explicit StaticResources(ProgramHandle program);
    ~StaticResources();

private:
    friend bool Gl::draw_static(const StaticBatch&);
    struct Storage;
    std::unique_ptr<Storage> storage_;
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

struct StaticBatch {
    StaticResources& resources;
    ProgramHandle program;
    bool diagnostic;
    const RenderView& view;
    const GBuffer& target;
    const StaticCallerState* caller;
    const std::shared_ptr<const StaticDrawSnapshot>& snapshot;
    StaticIdentity write_identity;
    StaticDrawStats& stats;
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
