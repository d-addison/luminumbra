#pragma once

// Step markers: one text line per simulation step so an external profiler can tell a slow step
// from a typical one. OFF by default. Set LUMINUMBRA_STEP_MARKERS=<file> to turn it on; the file
// then gets one tab-separated line per step:
//
//   step <pid> <tid> <label> <index> <start_ns> <end_ns> <thread_cpu_ns>
//
// start_ns and end_ns come from the steady clock (CLOCK_MONOTONIC on Linux, the clock that
// `perf record -k CLOCK_MONOTONIC` stamps its samples with). thread_cpu_ns is the CPU time the
// calling thread used inside the step; it is 0 where the platform has no per-thread CPU clock.
//
// Observation only. Nothing here is read by the simulation, a save, a hash or a checkpoint, and
// when the variable is unset a marker costs one relaxed atomic load.

#include "luminumbra_common/core/Environment.h"
#include "luminumbra_common/core/NativeFileOwner.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <optional>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#include <ctime>
#include <sys/syscall.h>
#endif

namespace Luminumbra::Core {

// FILETIME is a pair of 32-bit words in units of 100 ns. Keep the conversion
// independent of the platform headers so both carry and overflow are testable.
constexpr std::uint64_t ThreadTimeNs(std::uint32_t kernel_high,
                                     std::uint32_t kernel_low,
                                     std::uint32_t user_high,
                                     std::uint32_t user_low) {
    const auto kernel = (std::uint64_t{kernel_high} << 32) | kernel_low;
    const auto user = (std::uint64_t{user_high} << 32) | user_low;
    constexpr auto limit = UINT64_MAX / 100;
    return kernel > limit || user > limit - kernel ? 0 : (kernel + user) * 100;
}

constexpr std::uint64_t ThreadTimeDelta(std::optional<std::uint64_t> start,
                                        std::optional<std::uint64_t> end) {
    return start && end && *end >= *start ? *end - *start : 0;
}

class StepMarkerLog {
public:
    [[nodiscard]] static StepMarkerLog& Instance() {
        static StepMarkerLog log;
        return log;
    }

    [[nodiscard]] bool Enabled() const {
        return m_enabled.load(std::memory_order_relaxed);
    }

    void Write(const char* label,
               std::uint64_t index,
               std::uint64_t start_ns,
               std::uint64_t end_ns,
               std::uint64_t cpu_ns) {
        // A host and a joining process can share a path. Format before the single native append.
        char label_text[kLabelBytes];
        CopyLabel(label, label_text);
        char line[kLineBytes];
        const int length = std::snprintf(line,
                                         sizeof line,
                                         "step\t%llu\t%llu\t%s\t%llu\t%llu\t%llu\t%llu\n",
                                         static_cast<unsigned long long>(ProcessId()),
                                         static_cast<unsigned long long>(ThreadId()),
                                         label_text,
                                         static_cast<unsigned long long>(index),
                                         static_cast<unsigned long long>(start_ns),
                                         static_cast<unsigned long long>(end_ns),
                                         static_cast<unsigned long long>(cpu_ns));
        if (length <= 0 || static_cast<std::size_t>(length) >= sizeof line) {
            return;
        }
        const std::lock_guard lock(m_mutex);
        if (!m_file) {
            return;
        }
#if defined(_WIN32)
        const auto bytes = static_cast<DWORD>(length);
        DWORD written = 0;
        const bool complete =
            ::WriteFile(m_file->get(), line, bytes, &written, nullptr) != 0 && written == bytes;
#else
        const bool complete =
            ::write(m_file->get(), line, static_cast<std::size_t>(length)) == length;
#endif
        if (!complete) {
            // Another process could append before a retry. Leave any partial line unterminated
            // for the reader to refuse and stop writing to this file.
            m_enabled.store(false, std::memory_order_relaxed);
            m_file.reset();
        }
    }

    [[nodiscard]] static std::uint64_t NowNs() {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    }

    [[nodiscard]] static std::uint64_t ThreadCpuNs() {
        return ReadThreadCpuNs().value_or(0);
    }

    // On a new thread a successful first reading can still be zero.
    [[nodiscard]] static std::optional<std::uint64_t> ReadThreadCpuNs() {
#if defined(__linux__)
        timespec now{};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now) != 0) {
            return std::nullopt;
        }
        return static_cast<std::uint64_t>(now.tv_sec) * 1'000'000'000ULL +
               static_cast<std::uint64_t>(now.tv_nsec);
#elif defined(_WIN32)
        FILETIME created{}, exited{}, kernel{}, user{};
        if (!::GetThreadTimes(::GetCurrentThread(), &created, &exited, &kernel, &user)) {
            return std::nullopt;
        }
        return ThreadTimeNs(
            kernel.dwHighDateTime, kernel.dwLowDateTime, user.dwHighDateTime, user.dwLowDateTime);
#else
        return std::nullopt;
#endif
    }

private:
    StepMarkerLog() {
        const auto path = ReadEnvironment("LUMINUMBRA_STEP_MARKERS");
        if (!path || path->empty()) {
            return;
        }
#if defined(_WIN32)
        const auto file = ::CreateFileA(path->c_str(),
                                        FILE_APPEND_DATA,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        nullptr,
                                        OPEN_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL,
                                        nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return;
        }
#else
        const int file = ::open(path->c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
        if (file < 0) {
            return;
        }
#endif
        m_file.emplace(file);
        m_enabled.store(true, std::memory_order_relaxed);
    }
    ~StepMarkerLog() = default;
    StepMarkerLog(const StepMarkerLog&) = delete;
    StepMarkerLog& operator=(const StepMarkerLog&) = delete;

    [[nodiscard]] static std::uint64_t ProcessId() {
#if defined(__linux__)
        return static_cast<std::uint64_t>(::getpid());
#elif defined(_WIN32)
        return ::GetCurrentProcessId();
#else
        return 0;
#endif
    }
    [[nodiscard]] static std::uint64_t ThreadId() {
#if defined(__linux__)
        return static_cast<std::uint64_t>(::syscall(SYS_gettid));
#elif defined(_WIN32)
        return ::GetCurrentThreadId();
#else
        return 0;
#endif
    }

    // Match profkit.steps._LABEL, including its one-byte minimum and 64-byte maximum.
    static constexpr std::size_t kLabelBytes = 65;
    // 4 fixed bytes + two ids, four 20-digit numbers, the label, seven separators: well under this.
    static constexpr std::size_t kLineBytes = 384;

    static void CopyLabel(const char* label, char (&out)[kLabelBytes]) {
        std::size_t used = 0;
        for (; label && used + 1 < kLabelBytes && label[used] != '\0'; ++used) {
            const char ch = label[used];
            const bool allowed = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                                 (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == ':' ||
                                 ch == '+' || ch == '-';
            out[used] = allowed ? ch : '_';
        }
        if (used == 0) {
            out[used++] = '_';
        }
        out[used] = '\0';
    }

    std::atomic<bool> m_enabled{false};
    std::mutex m_mutex;
    std::optional<Filesystem::NativeFileOwner> m_file;
};

// Brackets one step. Construct it at the top of the step body.
class StepMarker {
public:
    StepMarker(const char* label, std::uint64_t index)
        : m_label(label)
        , m_index(index) {
        if (StepMarkerLog::Instance().Enabled()) {
            m_active = true;
            m_cpu = StepMarkerLog::ReadThreadCpuNs();
            m_start = StepMarkerLog::NowNs();
        }
    }
    ~StepMarker() {
        if (!m_active) {
            return;
        }
        const auto end = StepMarkerLog::NowNs();
        const auto cpu = StepMarkerLog::ReadThreadCpuNs();
        StepMarkerLog::Instance().Write(
            m_label, m_index, m_start, end, ThreadTimeDelta(m_cpu, cpu));
    }
    StepMarker(const StepMarker&) = delete;
    StepMarker& operator=(const StepMarker&) = delete;

private:
    const char* m_label;
    std::uint64_t m_index;
    std::uint64_t m_start = 0;
    std::optional<std::uint64_t> m_cpu;
    bool m_active = false;
};

} // namespace Luminumbra::Core
