#include "BackendRestart.h"

#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/core/Log.h"

#include <cerrno>
#include <cstdlib>
#include <system_error>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace Luminumbra::Client {

BackendRestart::~BackendRestart() {
    if (!wanted_)
        return;
    const auto program =
        Filesystem::ExecutablePath(arguments_.empty() ? nullptr : arguments_.front().c_str());
    LUMINUMBRA_CORE_WARN("Starting again with OpenGL");
    Log::GetCoreLogger()->flush();
    // Only for the new process. The saved choice stays, so the next launch tries it again.
#if defined(_WIN32)
    std::wstring line = GetCommandLineW(); // Windows may write into its argument.
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION started{};
    if (SetEnvironmentVariableW(L"LUMIN_RHI", L"gl") && CreateProcessW(program.c_str(),
                                                                       line.data(),
                                                                       nullptr,
                                                                       nullptr,
                                                                       FALSE,
                                                                       0,
                                                                       nullptr,
                                                                       nullptr,
                                                                       &startup,
                                                                       &started)) {
        CloseHandle(started.hThread);
        CloseHandle(started.hProcess);
        return;
    }
    const auto code = static_cast<int>(GetLastError());
#else
    std::vector<char*> arguments;
    for (auto& argument : arguments_)
        arguments.push_back(argument.data());
    arguments.push_back(nullptr);
    if (setenv("LUMIN_RHI", "gl", 1) == 0)
        execv(program.c_str(), arguments.data());
    const int code = errno;
#endif
    LUMINUMBRA_CORE_ERROR("The client could not start again: {}",
                          std::system_category().message(code));
}

} // namespace Luminumbra::Client
