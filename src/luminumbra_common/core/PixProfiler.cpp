// Built only by cmake/pix.cmake with LUMINUMBRA_ENABLE_PIX_MARKERS=ON.
#include "core/PixProfiler.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// Without USE_PIX, pix3.h turns every event into nothing in optimized builds.
#ifndef USE_PIX
#define USE_PIX
#endif
#include <WinPixEventRuntime/pix3.h>

namespace Luminumbra::Profiling {
namespace {
constexpr unsigned long long kScopeColor = 0xff4c9be8ull;
constexpr unsigned long long kFrameColor = 0xffe8a33dull;
} // namespace

// Names pass through "%s": a percent sign in a name is not a format directive.
void BeginPixEvent(const char* name) {
    PIXBeginEvent(kScopeColor, "%s", name);
}

void EndPixEvent() {
    PIXEndEvent();
}

void MarkPixFrame(const char* name) {
    PIXSetMarker(kFrameColor, "%s", name);
}

} // namespace Luminumbra::Profiling
