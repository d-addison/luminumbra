#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <string>

namespace Luminumbra::Rendering {

// CPU time each named render step took in one frame, from the very first frame.
// Nested steps are charged to the inner step only, so the steps never add up to
// more than the frame. Names must be string literals.
class FrameCpuSteps {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::size_t kMaxSteps = 40;
    static constexpr std::size_t kMaxDepth = 8;

    struct Step {
        const char* name = nullptr;
        double ms = 0.0;
    };

    class Scope {
    public:
        Scope(FrameCpuSteps& steps, const char* name)
            : m_steps(steps) {
            m_steps.begin(name, Clock::now());
        }
        ~Scope() {
            m_steps.end(Clock::now());
        }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        FrameCpuSteps& m_steps;
    };

    void begin(const char* name, Clock::time_point now) {
        charge(now);
        if (m_depth < kMaxDepth)
            m_open[m_depth] = slot(name);
        ++m_depth;
    }

    void end(Clock::time_point now) {
        if (m_depth == 0)
            return;
        charge(now);
        --m_depth;
    }

    // Steps of the finished frame. The next frame starts from zero.
    FrameCpuSteps take() {
        FrameCpuSteps frame = *this;
        *this = {};
        return frame;
    }

    double sum() const {
        double total = 0.0;
        for (std::size_t i = 0; i < m_count; ++i)
            total += m_steps[i].ms;
        return total;
    }

    Step slowest() const {
        Step best{"none", 0.0};
        for (std::size_t i = 0; i < m_count; ++i)
            if (m_steps[i].ms > best.ms)
                best = m_steps[i];
        return best;
    }

    // "slowest=GBuffer:12.300ms GBuffer=12.300 Shadow=0.400 unnamed=1.000".
    // Unnamed is the part of the render call that no step covers.
    std::string describe(double render_ms) const {
        const double unnamed = std::max(0.0, render_ms - sum());
        const Step worst = slowest();
        std::string text = "slowest=";
        text += unnamed > worst.ms ? "unnamed" : worst.name;
        text += ':' + number(std::max(unnamed, worst.ms)) + "ms";
        auto ordered = m_steps;
        std::stable_sort(ordered.begin(),
                         ordered.begin() + static_cast<std::ptrdiff_t>(m_count),
                         [](const Step& a, const Step& b) { return a.ms > b.ms; });
        for (std::size_t i = 0; i < m_count; ++i)
            text += std::string(" ") + ordered[i].name + '=' + number(ordered[i].ms);
        return text + " unnamed=" + number(unnamed);
    }

private:
    static std::string number(double value) {
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%.3f", value);
        return buffer;
    }

    void charge(Clock::time_point now) {
        if (m_depth > 0 && m_depth <= kMaxDepth && m_open[m_depth - 1] < kMaxSteps)
            m_steps[m_open[m_depth - 1]].ms +=
                std::chrono::duration<double, std::milli>(now - m_last).count();
        m_last = now;
    }

    std::size_t slot(const char* name) {
        for (std::size_t i = 0; i < m_count; ++i)
            if (m_steps[i].name == name)
                return i;
        if (m_count == kMaxSteps)
            return kMaxSteps;
        m_steps[m_count].name = name;
        return m_count++;
    }

    std::array<Step, kMaxSteps> m_steps{};
    std::array<std::size_t, kMaxDepth> m_open{};
    std::size_t m_count = 0;
    std::size_t m_depth = 0;
    Clock::time_point m_last{};
};

} // namespace Luminumbra::Rendering
