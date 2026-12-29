#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <optional>

namespace Luminumbra::Rendering {

struct DynamicResolutionConfig {
    double budget_ms = 0.0;  // GPU time allowed for one frame
    float max_scale = 1.0f;  // the player's render scale: never exceeded
    float min_scale = 0.5f;  // never go below
    float step = 0.05f;      // every scale used is max_scale minus a whole number of steps
    double headroom = 0.9;   // aim for this share of the budget
    int settle_samples = 8;  // ignored after a change, while history refills
    int raise_samples = 120; // calm samples needed before going up one step
    int raise_limit = 1920;  // longest wait after raises that did not hold
};

// Picks the internal render scale from measured GPU time. It knows nothing about the
// renderer, the clock or the simulation, so the same samples always give the same scales.
//
// Not connected yet (#98): RenderPipeline has to pass in resolved GPU timings and apply
// each returned scale through its resize path, which also resets temporal history.
//
// Every change reallocates render targets, so changes are few: one slow frame is ignored,
// a drop goes straight to the scale that should fit, and a raise is a single step. A raise
// that fails doubles the wait before the next one.
class DynamicResolution {
public:
    struct Sample {
        double gpu_ms = 0.0;
        // Scale of the frame this timing belongs to. Timings arrive frames late.
        float scale = 0.0f;
    };

    explicit DynamicResolution(const DynamicResolutionConfig& config)
        : m_config(config)
        , m_enabled(valid(config))
        , m_raise_wait(config.raise_samples) {
        if (m_enabled)
            m_last_level = static_cast<int>(
                std::floor((config.max_scale - config.min_scale) / config.step + 1e-3f));
    }

    bool enabled() const {
        return m_enabled;
    }

    float scale() const {
        return scale_at(m_level);
    }

    // Returns the new scale when it has to change. Pass nothing for a frame without a timing.
    std::optional<float> observe(const std::optional<Sample>& sample) {
        if (!m_enabled || !sample || !std::isfinite(sample->gpu_ms) || sample->gpu_ms <= 0.0 ||
            std::abs(sample->scale - scale()) > m_config.step * 0.25f)
            return std::nullopt;
        if (m_settle > 0) {
            --m_settle;
            return std::nullopt;
        }
        m_window[m_count++ % kWindow] = sample->gpu_ms;
        if (m_count < kWindow)
            return std::nullopt;

        const double typical = median();
        if (m_trial > 0 && --m_trial == 0 && m_level <= m_failed_level) {
            m_failed_level = -1; // the scale that failed before now holds
            m_raise_wait = m_config.raise_samples;
        }
        const double goal = m_config.budget_ms * m_config.headroom;
        if (typical > m_config.budget_ms) {
            m_calm = 0;
            if (m_level == m_last_level)
                return std::nullopt;
            int level = m_level + 1;
            if (m_trial > 0) {
                // The last raise failed: go back to the scale that held before it.
                m_trial = 0;
                m_failed_level = m_level;
                m_raise_wait = std::min(m_raise_wait * 2, m_config.raise_limit);
                return change_to(level);
            }
            while (level < m_last_level && expected(typical, level) > goal)
                ++level;
            return change_to(level);
        }
        if (m_level == 0 || expected(typical, m_level - 1) > goal) {
            m_calm = 0;
            return std::nullopt;
        }
        const int wait = m_level - 1 <= m_failed_level ? m_raise_wait : m_config.raise_samples;
        if (++m_calm < wait)
            return std::nullopt;
        m_trial = m_config.raise_samples;
        return change_to(m_level - 1);
    }

private:
    static constexpr std::size_t kWindow = 9;

    static bool valid(const DynamicResolutionConfig& c) {
        return std::isfinite(c.budget_ms) && c.budget_ms > 0.0 && std::isfinite(c.max_scale) &&
               std::isfinite(c.min_scale) && std::isfinite(c.step) && c.min_scale > 0.0f &&
               c.min_scale <= c.max_scale && c.step >= 0.01f && c.headroom > 0.0 &&
               c.headroom < 1.0 && c.settle_samples >= 0 && c.raise_samples > 0 &&
               c.raise_limit >= c.raise_samples;
    }

    float scale_at(int level) const {
        return m_config.max_scale - static_cast<float>(level) * m_config.step;
    }

    // Treats all GPU work as per-pixel. Fixed costs make a raise cheaper than this says.
    double expected(double ms, int level) const {
        const double ratio = scale_at(level) / scale();
        return ms * ratio * ratio;
    }

    double median() const {
        auto sorted = m_window;
        std::nth_element(sorted.begin(), sorted.begin() + kWindow / 2, sorted.end());
        return sorted[kWindow / 2];
    }

    float change_to(int level) {
        m_level = level;
        m_count = 0;
        m_calm = 0;
        m_settle = m_config.settle_samples;
        return scale();
    }

    DynamicResolutionConfig m_config;
    bool m_enabled = false;
    int m_last_level = 0;
    int m_level = 0;
    int m_settle = 0;
    int m_calm = 0;
    int m_raise_wait = 0;    // for a raise to m_failed_level or a higher scale
    int m_failed_level = -1; // the last scale that had to be given up right after a raise
    int m_trial = 0;         // samples left in which a drop counts against the last raise
    std::size_t m_count = 0;
    std::array<double, kWindow> m_window{};
};

} // namespace Luminumbra::Rendering
