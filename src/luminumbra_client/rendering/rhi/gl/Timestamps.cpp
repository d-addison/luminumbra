#include "../../BenchmarkGpuQueries.h"
#include "../ClientBackend.h"
#include "../PassResources.h"
#include "LegacyLabels.h"
#include "LegacyResources.h"
#include "ResourceTable.h"
#include "luminumbra_common/core/GraphicsPresetClassifier.h"

#include <glad/glad.h>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering {
namespace Rhi {
namespace {
struct TimestampSlot {
    bool issued = false;
    std::optional<u64> value;
};

ResourceTable& table() {
    static thread_local ResourceTable registry;
    return registry;
}

std::vector<TimestampSlot>& slots() {
    static thread_local std::vector<TimestampSlot> states;
    return states;
}
} // namespace

u32 Gl::query_name(TimestampHandle query) {
    const auto* slot = table().find(query);
    return slot ? slot->object : 0;
}

unsigned Timestamps::counter_bits() {
    if (without_opengl())
        return 0;
    GLint bits = 0;
    if (glGetQueryiv)
        glGetQueryiv(GL_TIMESTAMP, GL_QUERY_COUNTER_BITS, &bits);
    return bits > 0 && bits <= 64 ? static_cast<unsigned>(bits) : 0u;
}

bool Timestamps::software_renderer() {
    if (const auto* client = ClientBackend::current()) {
        const auto adapter = client->identity();
        return luminumbra::core::IsSoftwareGlRenderer(adapter.inputs.vendor,
                                                      adapter.inputs.renderer);
    }
    const auto identity = [](GLenum field) -> std::string_view {
        const auto* value = glGetString ? glGetString(field) : nullptr;
        return value ? reinterpret_cast<const char*>(value) : "";
    };
    return luminumbra::core::IsSoftwareGlRenderer(identity(GL_VENDOR), identity(GL_RENDERER));
}

bool Timestamps::supported() {
    if (without_opengl())
        return false;
    // GL_QUERY_RESULT_NO_WAIT is core in 4.4. Never fall back to a waiting read.
    if (!GLAD_GL_VERSION_4_4 || !glQueryCounter || !glGetQueryObjectui64v || !glGetQueryObjectiv ||
        !glGenQueries || !glDeleteQueries || !counter_bits())
        return false;
    // Software drivers keep per-frame timers. Paired pass timing refuses them at its own setup.
    return true;
}

void Timestamps::create(Query* queries, std::size_t count) {
    // Allocation is confined to ring setup. DSA makes labels visible before
    // the first stamp. Reserved names on older loaders need a first use.
    std::vector<GLuint> names(count);
    auto* ids = names.data();
    if (glCreateQueries)
        glCreateQueries(GL_TIMESTAMP, static_cast<GLsizei>(count), ids);
    else
        glGenQueries(static_cast<GLsizei>(count), ids);
    for (std::size_t i = 0; i < count; ++i) {
        Rhi::Gl::label_gl_object(GL_QUERY, ids[i], "gpu.timestamp");
        queries[i] = table().insert<ResourceKind::Timestamp>(ids[i]);
        if (const auto* slot = table().find(queries[i])) {
            const auto index = table().index(*slot);
            if (index == slots().size())
                slots().emplace_back();
            slots()[index] = {};
        }
    }
}

void Timestamps::destroy(const Query* queries, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        if (const auto* slot = table().find(queries[i])) {
            const GLuint name = slot->object;
            table().retire(queries[i]);
            glDeleteQueries(1, &name);
        }
    }
}

void Timestamps::label(Query query, const std::string& name) {
    if (const auto* slot = table().find(query))
        Rhi::Gl::label_gl_object(GL_QUERY, slot->object, name);
}

void Timestamps::stamp(Query query) {
    if (const auto* slot = table().find(query)) {
        auto& state = slots()[table().index(*slot)];
        state.value.reset();
        glQueryCounter(slot->object, GL_TIMESTAMP);
        if (!glCreateQueries && !state.issued)
            label(query, "gpu.timestamp");
        state.issued = true;
    }
}

void Timestamps::flush() {
    if (!without_opengl() && glFlush)
        glFlush();
}

bool Timestamps::available(Query query) {
    const auto* slot = table().find(query);
    if (!slot)
        return false;
    auto& state = slots()[table().index(*slot)];
    if (!state.issued)
        return false;
    if (!state.value) {
        GLint ready = GL_FALSE;
        glGetQueryObjectiv(slot->object, GL_QUERY_RESULT_AVAILABLE, &ready);
        if (ready != GL_TRUE)
            return false;
        GLuint64 value = 0;
        glGetQueryObjectui64v(slot->object, GL_QUERY_RESULT_NO_WAIT, &value);
        state.value = value;
    }
    return true;
}

bool Timestamps::pair_available(Query earlier, Query later) {
    if (!available(later))
        return false;
    const auto* slot = table().find(earlier);
    if (!slot)
        return false;
    auto& state = slots()[table().index(*slot)];
    if (!state.issued)
        return false;
    if (!state.value) {
        GLuint64 value = 0;
        glGetQueryObjectui64v(slot->object, GL_QUERY_RESULT_NO_WAIT, &value);
        state.value = value;
    }
    return true;
}

u64 Timestamps::result(Query query) {
    const auto* slot = table().find(query);
    if (!slot)
        throw std::logic_error("GPU timestamp unavailable");
    const auto& value = slots()[table().index(*slot)].value;
    if (!value)
        throw std::logic_error("GPU timestamp unavailable");
    return *value;
}

} // namespace Rhi

namespace {
std::vector<Rhi::TimestampHandle>& sweep() {
    static thread_local std::vector<Rhi::TimestampHandle> handles;
    return handles;
}
} // namespace

bool GlBenchmarkTimestamps::supported() {
    return Rhi::Timestamps::supported();
}
unsigned GlBenchmarkTimestamps::counter_bits() {
    return Rhi::Timestamps::counter_bits();
}
void GlBenchmarkTimestamps::create(std::uint32_t* ids, std::size_t count) {
    sweep().resize(count);
    Rhi::Timestamps::create(sweep().data(), count);
    for (std::size_t i = 0; i < count; ++i)
        ids[i] = static_cast<std::uint32_t>(i);
}
void GlBenchmarkTimestamps::destroy(const std::uint32_t*, std::size_t) {
    Rhi::Timestamps::destroy(sweep().data(), sweep().size());
    sweep().clear();
}
void GlBenchmarkTimestamps::stamp(std::uint32_t id) {
    Rhi::Timestamps::stamp(sweep().at(id));
}
std::uint64_t GlBenchmarkTimestamps::result(std::uint32_t id) {
    const auto query = sweep().at(id);
    if (!Rhi::Timestamps::available(query))
        throw std::runtime_error("GPU timestamp unavailable");
    return Rhi::Timestamps::result(query);
}

} // namespace Luminumbra::Rendering
