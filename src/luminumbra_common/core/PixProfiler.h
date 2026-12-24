#pragma once

// Sends the Profiler.h scopes to PIX timing captures. Only Profiler.h includes this header,
// and only when CMake sets LUMINUMBRA_ENABLE_PIX_MARKERS. pix3.h stays inside PixProfiler.cpp.

namespace Luminumbra::Profiling {

void BeginPixEvent(const char* name);
void EndPixEvent();
void MarkPixFrame(const char* name);

// PIX pairs events per thread, so a scope must end on the thread that opened it.
class PixScope {
public:
    explicit PixScope(const char* name) {
        BeginPixEvent(name);
    }
    ~PixScope() {
        EndPixEvent();
    }
    PixScope(const PixScope&) = delete;
    PixScope& operator=(const PixScope&) = delete;
};

} // namespace Luminumbra::Profiling

#define LUMIN_PROFILE_JOIN_IMPL(a, b) a##b
#define LUMIN_PROFILE_JOIN(a, b) LUMIN_PROFILE_JOIN_IMPL(a, b)
#define LUMIN_PROFILE_FRAME() ::Luminumbra::Profiling::MarkPixFrame("Frame")
#define LUMIN_PROFILE_FRAME_N(name) ::Luminumbra::Profiling::MarkPixFrame(name)
#define LUMIN_PROFILE_ZONE() LUMIN_PROFILE_ZONE_N(__func__)
#define LUMIN_PROFILE_ZONE_N(name)                                                                 \
    const ::Luminumbra::Profiling::PixScope LUMIN_PROFILE_JOIN(lumin_profile_zone_, __LINE__)(name)
// Plots, messages and thread names stay Tracy-only.
#define LUMIN_PROFILE_PLOT(name, val)
#define LUMIN_PROFILE_MSG(txt, size)
#define LUMIN_PROFILE_THREAD(name)
#define LUMIN_PROFILE_LOCK(type, variable, mutex, name)                                            \
    auto variable = [&]() {                                                                        \
        LUMIN_PROFILE_ZONE_N(name);                                                                \
        return type(mutex);                                                                        \
    }()
#define LUMIN_PROFILE_WAIT(name, ...)                                                              \
    [&]() {                                                                                        \
        LUMIN_PROFILE_ZONE_N(name);                                                                \
        return (__VA_ARGS__);                                                                      \
    }()
