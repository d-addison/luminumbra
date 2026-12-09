#pragma once

#include <cstddef>

namespace Luminumbra::Persistence::PublicationFilesystem::Detail {

enum class DirectoryStep {
    Entry,
    Ignored,
    End,
    Failed,
    Exhausted
};

// A directory backend may ignore dot entries, but every read consumes budget.
// Failures and end-of-stream are terminal; neither is retried. Keeping this
// control flow constexpr also permits compile-only fault-injection checks.
template<typename Read>
constexpr DirectoryStep ScanDirectory(std::size_t& remaining, const Read& read) {
    while (remaining != 0) {
        --remaining;
        const auto step = read();
        if (step != DirectoryStep::Ignored)
            return step;
    }
    return DirectoryStep::Exhausted;
}

// Native directory records carry byte lengths and offsets. Validate by
// subtraction before forming a UTF-16 view or advancing within the buffer.
constexpr bool WindowsDirectoryRecordFits(std::size_t available,
                                          std::size_t header,
                                          std::size_t name_bytes,
                                          std::size_t next,
                                          std::size_t alignment) {
    return header != 0 && header <= available && name_bytes != 0 && name_bytes % 2 == 0 &&
           name_bytes <= available - header && alignment != 0 &&
           (next == 0 || (next % alignment == 0 && next >= header && name_bytes <= next - header &&
                          next <= available && header <= available - next));
}

} // namespace Luminumbra::Persistence::PublicationFilesystem::Detail
