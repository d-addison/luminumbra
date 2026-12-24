#include "CallGuard.h"

#include "core/Log.h"

#include <glad/glad.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <string_view>
#include <utility>

namespace Luminumbra::Rendering::Rhi::Gl::CallGuard {
namespace {

// More than the loader asks for. install() fails rather than leave a function out.
constexpr std::size_t capacity = 900;

struct Entry {
    std::string name;
    std::atomic<bool> used{false};
};
struct Table {
    std::array<Entry, capacity> entries;
    std::size_t count = 0;
    bool full = false;
    bool loaded = false; // The loader's own questions are no mistake.
    Entry integers;
    std::mutex mutex;
    std::vector<std::string> used;
};
Table& table() {
    static Table instance;
    return instance;
}

void report(Entry& entry) {
    if (entry.used.exchange(true))
        return;
    auto& all = table();
    {
        const std::lock_guard lock(all.mutex);
        all.used.push_back(entry.name);
    }
    LUMINUMBRA_CORE_ERROR("{} was called without an OpenGL context", entry.name);
}

// The callers pass other arguments, which the calling conventions of our platforms let a
// function ignore. A result reads as zero.
template<std::size_t Index>
std::uintptr_t GLAPIENTRY nothing() {
    report(table().entries[Index]);
    return 0;
}
using Function = std::uintptr_t(GLAPIENTRY*)();
template<std::size_t... Index>
constexpr std::array<Function, sizeof...(Index)> make(std::index_sequence<Index...>) {
    return {&nothing<Index>...};
}
constexpr auto functions = make(std::make_index_sequence<capacity>{});

// The loader asks these which version it has and which extensions there are. It gives up
// without any extension, so there is one without a name.
const GLubyte* GLAPIENTRY text(GLenum name) {
    return reinterpret_cast<const GLubyte*>(name == GL_VERSION ? "4.5.0" : "");
}
const GLubyte* GLAPIENTRY extension(GLenum, GLuint) {
    return text(GL_NONE);
}
void GLAPIENTRY integers(GLenum name, GLint* value) {
    auto& all = table();
    if (all.loaded)
        report(all.integers);
    *value = name == GL_NUM_EXTENSIONS ? 1 : 0;
}

void* load(const char* name) {
    const std::string_view wanted(name);
    if (wanted == "glGetString")
        return reinterpret_cast<void*>(&text);
    if (wanted == "glGetStringi")
        return reinterpret_cast<void*>(&extension);
    if (wanted == "glGetIntegerv")
        return reinterpret_cast<void*>(&integers);
    auto& all = table();
    if (all.count == capacity) {
        all.full = true;
        return nullptr;
    }
    auto& entry = all.entries[all.count];
    entry.name = name;
    entry.used = false;
    return reinterpret_cast<void*>(functions[all.count++]);
}

} // namespace

bool install() {
    auto& all = table();
    all.count = 0;
    all.full = all.loaded = false;
    all.integers.name = "glGetIntegerv";
    all.integers.used = false;
    all.used.clear();
    all.loaded = gladLoadGLLoader(&load) && !all.full;
    return all.loaded;
}

std::vector<std::string> used() {
    auto& all = table();
    const std::lock_guard lock(all.mutex);
    return all.used;
}

} // namespace Luminumbra::Rendering::Rhi::Gl::CallGuard
