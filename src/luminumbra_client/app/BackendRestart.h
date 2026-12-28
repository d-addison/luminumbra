#pragma once

#include <string>
#include <vector>

namespace Luminumbra::Client {

// Starts the client again on OpenGL after its graphics device was lost. A new process gets
// a new window, context and input, and nothing of the lost device can reach it.
// Declare it first in main(): it acts when it goes, after everything else has gone.
class BackendRestart {
public:
    BackendRestart(int argc, char* const* argv)
        : arguments_(argv, argv + argc) {}
    ~BackendRestart();
    BackendRestart(const BackendRestart&) = delete;
    BackendRestart& operator=(const BackendRestart&) = delete;

    void request() {
        wanted_ = true;
    }

private:
    std::vector<std::string> arguments_;
    bool wanted_ = false;
};

} // namespace Luminumbra::Client
