#include "debug/DeveloperLogSink.h"

#include <utility>

namespace Luminumbra::Client::Debug {
void DeveloperLogSink::Push(LogSeverity severity,
                            std::string_view message,
                            std::chrono::system_clock::time_point timestamp) {
    std::lock_guard lock(m_mutex);
    if (m_closed)
        return;
    const bool truncated = message.size() > kMessageLimit;
    std::string bounded(message.substr(0, kMessageLimit));
    if (truncated)
        ++m_truncations;
    while (m_count == kRecordLimit || m_bytes + bounded.size() > kByteLimit) {
        RemoveOldest();
        ++m_evictions;
    }
    const auto tail = (m_head + m_count) % kRecordLimit;
    m_bytes += bounded.size();
    m_records[tail] = {severity, timestamp, ++m_sequence, std::move(bounded), truncated};
    ++m_count;
}
void DeveloperLogSink::RemoveOldest() {
    auto& message = m_records[m_head].message;
    m_bytes -= message.size();
    // An eviction by byte budget can leave many empty slots. Release their storage.
    std::string{}.swap(message);
    m_head = (m_head + 1) % kRecordLimit;
    --m_count;
}
std::vector<DeveloperLogRecord> DeveloperLogSink::Snapshot(LogSeverity minimum) const {
    std::lock_guard lock(m_mutex);
    std::vector<DeveloperLogRecord> result;
    result.reserve(m_count);
    for (std::size_t i = 0; i < m_count; ++i) {
        const auto& record = m_records[(m_head + i) % kRecordLimit];
        if (record.severity >= minimum)
            result.push_back(record);
    }
    return result;
}
void DeveloperLogSink::Clear() {
    std::lock_guard lock(m_mutex);
    while (m_count != 0)
        RemoveOldest();
}
void DeveloperLogSink::Close() {
    std::lock_guard lock(m_mutex);
    m_closed = true;
}
std::size_t DeveloperLogSink::RetainedBytes() const {
    std::lock_guard lock(m_mutex);
    return m_bytes;
}
std::uint64_t DeveloperLogSink::Evictions() const {
    std::lock_guard lock(m_mutex);
    return m_evictions;
}
std::uint64_t DeveloperLogSink::Truncations() const {
    std::lock_guard lock(m_mutex);
    return m_truncations;
}
std::size_t DeveloperLogSink::RetainedCapacity() const {
    std::lock_guard lock(m_mutex);
    std::size_t capacity = 0;
    for (std::size_t i = 0; i < m_count; ++i)
        capacity += m_records[(m_head + i) % kRecordLimit].message.capacity();
    return capacity;
}
} // namespace Luminumbra::Client::Debug
