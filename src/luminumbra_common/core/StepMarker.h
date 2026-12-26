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

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

#if defined(__linux__)
#include <ctime>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace Luminumbra::Core {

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
        // The whole line is formatted first and handed to the file in ONE write. Several processes
        // may append to the same file (a host and a joining process given one path), and the file
        // is opened in append mode, so each write lands whole; a line split across two writes could
        // be interleaved with another process's line and merge its digits.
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
        if (length <= 0 || static_cast<std::size_t>(length) >= sizeof line)
            return; // cannot happen with the bounded label; a cut line would be worse than none
        const std::lock_guard lock(m_mutex);
        if (!m_file)
            return;
        // Flushed per line: the buffer is empty before each line, so the line goes out as a single
        // write, and a killed process still leaves every step it finished.
        std::fwrite(line, 1, static_cast<std::size_t>(length), m_file);
        std::fflush(m_file);
    }

    [[nodiscard]] static std::uint64_t NowNs() {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    }

    [[nodiscard]] static std::uint64_t ThreadCpuNs() {
#if defined(__linux__)
        timespec now{};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now) != 0)
            return 0;
        return static_cast<std::uint64_t>(now.tv_sec) * 1'000'000'000ULL +
               static_cast<std::uint64_t>(now.tv_nsec);
#else
        return 0;
#endif
    }

private:
    StepMarkerLog() {
        const auto path = ReadEnvironment("LUMINUMBRA_STEP_MARKERS");
        if (!path || path->empty())
            return;
        // Append: the host and a joining process may be given the same path by mistake, and a
        // line is written whole, so the file stays readable.
        m_file = std::fopen(path->c_str(), "ae");
        m_enabled.store(m_file != nullptr, std::memory_order_relaxed);
    }
    ~StepMarkerLog() {
        if (m_file)
            std::fclose(m_file);
    }
    StepMarkerLog(const StepMarkerLog&) = delete;
    StepMarkerLog& operator=(const StepMarkerLog&) = delete;

    [[nodiscard]] static std::uint64_t ProcessId() {
#if defined(__linux__)
        return static_cast<std::uint64_t>(::getpid());
#else
        return 0;
#endif
    }
    [[nodiscard]] static std::uint64_t ThreadId() {
#if defined(__linux__)
        return static_cast<std::uint64_t>(::syscall(SYS_gettid));
#else
        return 0;
#endif
    }

    // A label is a short literal; it is cut at 64 bytes and anything that would break the line
    // (tab, newline, other control bytes) becomes '_'.
    static constexpr std::size_t kLabelBytes = 65;
    // 4 fixed bytes + two ids, four 20-digit numbers, the label, seven separators: well under this.
    static constexpr std::size_t kLineBytes = 384;

    static void CopyLabel(const char* label, char (&out)[kLabelBytes]) {
        std::size_t used = 0;
        for (; label && label[used] != '\0' && used + 1 < kLabelBytes; ++used) {
            const auto byte = static_cast<unsigned char>(label[used]);
            out[used] = (byte < 0x20 || byte == 0x7f) ? '_' : label[used];
        }
        out[used] = '\0';
    }

    std::atomic<bool> m_enabled{false};
    std::mutex m_mutex;
    std::FILE* m_file = nullptr;
};

// Brackets one step. Construct it at the top of the step body.
class StepMarker {
public:
    StepMarker(const char* label, std::uint64_t index)
        : m_label(label)
        , m_index(index) {
        if (StepMarkerLog::Instance().Enabled()) {
            m_active = true;
            m_cpu = StepMarkerLog::ThreadCpuNs();
            m_start = StepMarkerLog::NowNs();
        }
    }
    ~StepMarker() {
        if (!m_active)
            return;
        const auto end = StepMarkerLog::NowNs();
        const auto cpu = StepMarkerLog::ThreadCpuNs();
        StepMarkerLog::Instance().Write(m_label, m_index, m_start, end, cpu - m_cpu);
    }
    StepMarker(const StepMarker&) = delete;
    StepMarker& operator=(const StepMarker&) = delete;

private:
    const char* m_label;
    std::uint64_t m_index;
    std::uint64_t m_start = 0;
    std::uint64_t m_cpu = 0;
    bool m_active = false;
};

} // namespace Luminumbra::Core
