#pragma once

#include <cstddef>
#include <cstdint>
#include <map>

namespace Luminumbra::Net {

// Fixed-window limits for untrusted peers. A busy source spends its own allowance before it
// can use the shared one, and the number of remembered sources is bounded by the shared limit.
class DiscoveryBudget {
public:
    DiscoveryBudget(std::uint64_t window_ms, std::size_t per_source, std::size_t total)
        : m_window_ms(window_ms)
        , m_per_source(per_source)
        , m_total(total) {}

    bool Consume(std::uint32_t source, std::uint64_t now_ms) {
        const auto window = now_ms / m_window_ms;
        if (window != m_window) {
            m_window = window;
            m_used = 0;
            m_sources.clear();
        }
        if (m_used >= m_total)
            return false;
        auto& used = m_sources[source];
        if (used >= m_per_source)
            return false;
        ++used;
        ++m_used;
        return true;
    }

private:
    std::uint64_t m_window_ms;
    std::size_t m_per_source;
    std::size_t m_total;
    std::uint64_t m_window = 0;
    std::size_t m_used = 0;
    std::map<std::uint32_t, std::size_t> m_sources;
};

} // namespace Luminumbra::Net
