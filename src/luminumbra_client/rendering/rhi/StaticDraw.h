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
struct StaticGlass;

namespace Gl {
bool draw_static(const StaticBatch&);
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

private:
    friend bool Gl::draw_static(const StaticBatch&);
    friend bool Gl::valid_static_glass(const StaticGlass&);
    friend void Gl::draw_static_glass(const StaticGlass&, ProgramHandle);
    struct Storage;
    friend struct StaticGlass;
    std::shared_ptr<Storage> storage_;
};

// References only the original pass and prepared generation. A resize or
// replacement can retire both without keeping any GL resources alive.
struct StaticGlass {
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
