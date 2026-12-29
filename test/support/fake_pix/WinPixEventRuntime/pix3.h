#pragma once
// Test stand-in for the calls PixProfiler.cpp makes. It is not a copy of Microsoft's header.
#include <string>
#include <vector>

#if !defined(USE_PIX)
#error The real pix3.h drops every event unless USE_PIX is defined first.
#endif

namespace FakePix {
inline std::vector<std::string>& Calls() {
    static std::vector<std::string> calls;
    return calls;
}
} // namespace FakePix

inline void PIXBeginEvent(unsigned long long, const char* format, const char* name) {
    FakePix::Calls().push_back(std::string("begin ") + format + " " + name);
}
inline void PIXEndEvent() {
    FakePix::Calls().push_back("end");
}
inline void PIXSetMarker(unsigned long long, const char* format, const char* name) {
    FakePix::Calls().push_back(std::string("mark ") + format + " " + name);
}
