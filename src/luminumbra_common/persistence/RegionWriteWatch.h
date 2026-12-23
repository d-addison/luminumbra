#pragma once

#include "core/NativeFileOwner.h"

#include <memory>

#if defined(__linux__)
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <linux/magic.h>
#include <sys/inotify.h>
#include <sys/vfs.h>
#include <unordered_map>
#elif defined(_WIN32)
#include <winioctl.h>
#endif

namespace Luminumbra::Persistence::detail {

// A native file version can repeat within a timestamp tick. Follow the actual
// staging object across publication so a second writer invalidates its digest
// even if the length, mtime and change time all compare equal. Failure to
// establish or maintain an observation always falls back to member validation.
class RegionWriteWatch {
public:
    RegionWriteWatch() = default;
    RegionWriteWatch(const RegionWriteWatch&) = delete;
    RegionWriteWatch& operator=(const RegionWriteWatch&) = delete;

#if defined(__linux__)
    // Install before writing. Inotify follows the inode, including through
    // hard links and rename. A directory watch would lose track at publication.
    bool arm(int file) {
        struct statfs volume {};
        if (::fstatfs(file, &volume) != 0)
            return false;
        // Remote changes are not delivered to local inotify queues.
        switch (static_cast<unsigned long>(volume.f_type)) {
            case EXT4_SUPER_MAGIC:
            case XFS_SUPER_MAGIC:
            case BTRFS_SUPER_MAGIC:
            case TMPFS_MAGIC:
            case OVERLAYFS_SUPER_MAGIC:
            case F2FS_SUPER_MAGIC:
                break;
            default:
                return false;
        }
        // All outstanding region writes on the owner thread share one descriptor.
        static thread_local std::weak_ptr<Queue> active;
        m_queue = active.lock();
        if (!m_queue) {
            m_queue = std::make_shared<Queue>();
            active = m_queue;
        }
        // Empty the shared queue periodically during a large staging batch.
        if (m_queue->reliable && !m_queue->states.empty() && m_queue->states.size() % 256 == 0)
            m_queue->drain();
        if (m_queue->fd.get() < 0 || !m_queue->reliable)
            return false;
        std::array<char, 64> name{};
        std::snprintf(name.data(), name.size(), "/proc/self/fd/%d", file);
        m_id = ::inotify_add_watch(m_queue->fd.get(),
                                   name.data(),
                                   IN_OPEN | IN_CLOSE | IN_MODIFY | IN_ATTRIB | IN_MASK_CREATE);
        return m_id >= 0 && m_queue->states.emplace(m_id, State::Created).second;
    }

    ~RegionWriteWatch() {
        if (m_id >= 0) {
            m_queue->states.erase(m_id);
            ::inotify_rm_watch(m_queue->fd.get(), m_id);
        }
    }

    bool unchanged() const {
        if (m_id < 0 || !m_queue->reliable)
            return false;
        m_queue->drain();
        const auto it = m_queue->states.find(m_id);
        return m_queue->reliable && it != m_queue->states.end() && it->second == State::Closed;
    }

private:
    // Expect the writer's modification and close, then only completed read-only
    // opens. In particular a writable mapping can outlive its original descriptor.
    enum class State {
        Created,
        Written,
        Closed,
        Reading,
        Invalid
    };
    struct Queue {
        Filesystem::NativeFileOwner fd{::inotify_init1(IN_CLOEXEC | IN_NONBLOCK)};
        std::unordered_map<int, State> states;
        bool reliable = true;

        void drain() {
            // Inode watches have no name payload. Bound work even under continuous
            // external activity. Loss or ambiguity costs a reread, never a cache hit.
            std::array<char, 4096> events;
            for (unsigned batch = 0; batch < 64; ++batch) {
                const auto bytes = ::read(fd.get(), events.data(), sizeof(events));
                if (bytes < 0 && errno == EAGAIN)
                    return;
                if (bytes <= 0 || static_cast<std::size_t>(bytes) % sizeof(inotify_event) != 0)
                    break;
                for (std::size_t offset = 0; offset < static_cast<std::size_t>(bytes);
                     offset += sizeof(inotify_event)) {
                    inotify_event event{};
                    std::memcpy(&event, events.data() + offset, sizeof(event));
                    if (event.len != 0 || (event.mask & IN_Q_OVERFLOW) != 0) {
                        reliable = false;
                        return;
                    }
                    const auto it = states.find(event.wd);
                    if (it == states.end())
                        continue;
                    auto& state = it->second;
                    if (state == State::Created && event.mask == IN_MODIFY)
                        state = State::Written;
                    else if (state == State::Written && event.mask == IN_CLOSE_WRITE)
                        state = State::Closed;
                    else if (state == State::Closed && event.mask == IN_OPEN)
                        state = State::Reading;
                    else if (state == State::Reading && event.mask == IN_CLOSE_NOWRITE)
                        state = State::Closed;
                    else
                        state = State::Invalid;
                }
            }
            reliable = false;
        }
    };
    std::shared_ptr<Queue> m_queue;
    int m_id = -1;
#elif defined(_WIN32)
    // Arm after flushing while the writer still excludes other opens. An
    // attributes-only handle opened by ID does not pin the staging name. A
    // level 2 oplock breaks on writes without blocking the other writer.
    bool arm(HANDLE file) {
        // Bound retained handles independently of the snapshot member count.
        if (s_pending >= 256)
            return false;
        FILE_ID_INFO identity{};
        if (!::GetFileInformationByHandleEx(file, FileIdInfo, &identity, sizeof(identity)))
            return false;
        FILE_ID_DESCRIPTOR id{};
        id.dwSize = sizeof(id);
        id.Type = ExtendedFileIdType;
        id.ExtendedFileId = identity.FileId;
        m_file = ::OpenFileById(file,
                                &id,
                                FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr,
                                FILE_FLAG_OVERLAPPED);
        if (m_file == INVALID_HANDLE_VALUE)
            return false;
        DWORD bytes = 0;
        m_pending =
            !::DeviceIoControl(
                m_file, FSCTL_REQUEST_OPLOCK_LEVEL_2, nullptr, 0, nullptr, 0, &bytes, &m_request) &&
            ::GetLastError() == ERROR_IO_PENDING;
        if (m_pending)
            ++s_pending;
        return m_pending;
    }

    ~RegionWriteWatch() {
        if (m_pending) {
            ::CancelIoEx(m_file, &m_request);
            DWORD bytes = 0;
            ::GetOverlappedResult(m_file, &m_request, &bytes, TRUE);
            --s_pending;
        }
        if (m_file != INVALID_HANDLE_VALUE)
            ::CloseHandle(m_file);
    }

    bool unchanged() const {
        DWORD bytes = 0;
        return m_pending && !::GetOverlappedResult(m_file, &m_request, &bytes, FALSE) &&
               ::GetLastError() == ERROR_IO_INCOMPLETE;
    }

private:
    static inline thread_local unsigned s_pending = 0;
    HANDLE m_file = INVALID_HANDLE_VALUE;
    // GetOverlappedResult takes a non-const OVERLAPPED*, also from the const unchanged().
    mutable OVERLAPPED m_request{};
    bool m_pending = false;
#else
    bool arm(int) {
        return false;
    }
    bool unchanged() const {
        return false;
    }
#endif
};

} // namespace Luminumbra::Persistence::detail
