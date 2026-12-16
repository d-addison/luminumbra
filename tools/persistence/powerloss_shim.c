#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Diagnostic Linux interposer. All internal I/O uses raw syscalls. The fixed
 * limits are 16 MiB per file, 4096 directory entries, 1 MiB per log record. */
#define RECORD_CAP (1024 * 1024)
#define FILE_CAP (16 * 1024 * 1024)
struct logger {
    atomic_flag lock;
    unsigned long sequence;
    int initialized;
    int fd;
    char root[4096];
    char record[RECORD_CAP];
    size_t used;
    size_t logged_bytes;
    size_t blob_bytes;
    int overflow;
};
static struct logger* state(void) {
    static struct logger value = {.lock = ATOMIC_FLAG_INIT, .fd = -1};
    return &value;
}
static int* inside(void) {
    static _Thread_local int value;
    return &value;
}
static int raw_open(const char* path, int flags, mode_t mode) {
    return (int)syscall(SYS_openat, AT_FDCWD, path, flags, mode);
}
static int write_all(int fd, const void* data, size_t size) {
    const char* cursor = data;
    while (size) {
        ssize_t count = syscall(SYS_write, fd, cursor, size);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return 0;
        cursor += count;
        size -= (size_t)count;
    }
    return 1;
}
static void add(struct logger* s, const char* format, ...) {
    if (s->overflow)
        return;
    va_list args;
    va_start(args, format);
    int count = vsnprintf(s->record + s->used, RECORD_CAP - s->used, format, args);
    va_end(args);
    if (count < 0 || (size_t)count >= RECORD_CAP - s->used)
        s->overflow = 1;
    else
        s->used += (size_t)count;
}
static void quoted(struct logger* s, const char* value) {
    add(s, "\"");
    for (size_t i = 0; value[i] && i < 4096; ++i) {
        unsigned char ch = (unsigned char)value[i];
        if (ch >= 128) {
            s->overflow = 1;
            break;
        }
        if (ch == '"' || ch == '\\')
            add(s, "\\%c", ch);
        else if (ch < 32)
            add(s, "\\u%04x", ch);
        else
            add(s, "%c", ch);
    }
    add(s, "\"");
}
static void begin(struct logger* s, const char* kind, const struct stat* info) {
    s->used = 0;
    s->overflow = 0;
    add(s,
        "{\"seq\":%lu,\"event\":\"%s\",\"dev\":%llu,\"ino\":%llu",
        ++s->sequence,
        kind,
        (unsigned long long)info->st_dev,
        (unsigned long long)info->st_ino);
}
static void finish(struct logger* s) {
    add(s, "}\n");
    if (s->sequence > 100000 || s->logged_bytes + s->used > 64u * 1024u * 1024u) {
        const char message[] = "{\"event\":\"error\",\"reason\":\"observation_budget\"}\n";
        (void)write_all(s->fd, message, sizeof(message) - 1);
        syscall(SYS_close, s->fd);
        s->fd = -1;
        return;
    }
    s->logged_bytes += s->used;
    if (s->overflow) {
        const char message[] =
            "{\"event\":\"error\",\"reason\":\"record_limit_or_non_ascii_name\"}\n";
        (void)write_all(s->fd, message, sizeof(message) - 1);
    } else
        (void)write_all(s->fd, s->record, s->used);
}
static struct logger* enter(void) {
    if (*inside() || !getenv("LUM_PL_LOG"))
        return NULL;
    *inside() = 1;
    struct logger* s = state();
    while (atomic_flag_test_and_set(&s->lock)) {}
    if (!s->initialized) {
        s->initialized = 1;
        const char* root = getenv("LUM_RQ_DIR");
        const char* log = getenv("LUM_PL_LOG");
        if (root && strlen(root) < sizeof(s->root)) {
            strcpy(s->root, root);
            s->fd = raw_open(log, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
            struct stat info;
            if (s->fd >= 0 &&
                syscall(SYS_newfstatat, AT_FDCWD, root, &info, AT_SYMLINK_NOFOLLOW) == 0) {
                begin(s, "root", &info);
                finish(s);
            }
        }
    }
    return s;
}
static void leave(struct logger* s) {
    atomic_flag_clear(&s->lock);
    *inside() = 0;
}
/* A recovery hook may stop before the first write or barrier. Bind the real
 * root at process start, without flushing anything in the observed tree. */
__attribute__((constructor)) static void observe_root(void) {
    struct logger* s = enter();
    if (s)
        leave(s);
}
static int relevant(struct logger* s, int fd) {
    char link[64], path[4096];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t count = syscall(SYS_readlinkat, AT_FDCWD, link, path, sizeof(path) - 1);
    if (count < 0)
        return 0;
    path[count] = 0;
    size_t length = strlen(s->root);
    return length && strncmp(path, s->root, length) == 0 &&
           (path[length] == 0 || path[length] == '/');
}
struct linux_entry {
    uint64_t ino;
    int64_t offset;
    unsigned short length;
    unsigned char type;
    char name[];
};
static void directory(struct logger* s, int fd, const struct stat* info) {
    char link[64];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    int copy = raw_open(link, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    begin(s, "fsync_dir", info);
    add(s, ",\"entries\":[");
    unsigned entries = 0;
    _Alignas(struct linux_entry) char buffer[8192];
    if (copy < 0)
        s->overflow = 1;
    while (copy >= 0 && !s->overflow) {
        long count = syscall(SYS_getdents64, copy, buffer, sizeof(buffer));
        if (count == 0)
            break;
        if (count < 0) {
            s->overflow = 1;
            break;
        }
        for (long offset = 0; offset < count;) {
            const struct linux_entry* entry = (const void*)(buffer + offset);
            if (entry->length < 20 || offset + entry->length > count) {
                s->overflow = 1;
                break;
            }
            offset += entry->length;
            if (!strcmp(entry->name, ".") || !strcmp(entry->name, ".."))
                continue;
            if (++entries > 4096) {
                s->overflow = 1;
                break;
            }
            struct stat child;
            if (syscall(SYS_newfstatat, copy, entry->name, &child, AT_SYMLINK_NOFOLLOW) != 0) {
                s->overflow = 1;
                break;
            }
            add(s, "%s{\"name\":", entries > 1 ? "," : "");
            quoted(s, entry->name);
            add(s,
                ",\"ino\":%llu,\"dev\":%llu,\"type\":\"%s\"",
                (unsigned long long)child.st_ino,
                (unsigned long long)child.st_dev,
                S_ISDIR(child.st_mode)   ? "dir"
                : S_ISREG(child.st_mode) ? "file"
                                         : "symlink");
            if (S_ISLNK(child.st_mode)) {
                char target[4096];
                ssize_t length =
                    syscall(SYS_readlinkat, copy, entry->name, target, sizeof(target) - 1);
                if (length < 0)
                    s->overflow = 1;
                else {
                    target[length] = 0;
                    add(s, ",\"target\":");
                    quoted(s, target);
                }
            }
            add(s, "}");
        }
    }
    if (copy >= 0)
        syscall(SYS_close, copy);
    add(s, "]");
    finish(s);
}
static void file_data(struct logger* s, int fd, const struct stat* info) {
    begin(s, "fsync_file", info);
    add(s, ",\"size\":%lld", (long long)info->st_size);
    if (info->st_size < 0 || info->st_size > FILE_CAP) {
        add(s, ",\"error\":\"too_large\"");
        finish(s);
        return;
    }
    if ((size_t)info->st_size > 64u * 1024u * 1024u - s->blob_bytes) {
        add(s, ",\"error\":\"blob_budget\"");
        finish(s);
        return;
    }
    s->blob_bytes += (size_t)info->st_size;
    const char* base = getenv("LUM_PL_BLOBS");
    char destination[4096], source[64];
    const char* log = getenv("LUM_PL_LOG");
    const char* name = strrchr(log, '/');
    name = name ? name + 1 : log;
    int length = snprintf(
        destination, sizeof(destination), "%s/%s.%lu.blob", base ? base : "", name, s->sequence);
    snprintf(source, sizeof(source), "/proc/self/fd/%d", fd);
    int input = raw_open(source, O_RDONLY | O_CLOEXEC, 0);
    int output =
        length > 0 && (size_t)length < sizeof(destination) && base
            ? raw_open(destination, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600)
            : -1;
    char buffer[8192];
    off_t position = 0;
    int ok = input >= 0 && output >= 0;
    while (ok && position < info->st_size) {
        size_t size = (size_t)(info->st_size - position);
        if (size > sizeof(buffer))
            size = sizeof(buffer);
        ssize_t count = syscall(SYS_pread64, input, buffer, size, position);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0 || !write_all(output, buffer, (size_t)count)) {
            ok = 0;
            break;
        }
        position += count;
    }
    if (input >= 0)
        syscall(SYS_close, input);
    if (output >= 0 && syscall(SYS_close, output) != 0)
        ok = 0;
    if (!ok)
        add(s, ",\"error\":\"blob_copy_failed\"");
    else {
        add(s, ",\"blob\":");
        quoted(s, destination);
    }
    finish(s);
}
/* Armed explicitly by a snapshot hook, only on the calling worker thread.
 * A refused barrier must never enter the successful flush history. */
static _Thread_local int fail_directory_sync;
void lum_pl_fail_next_directory_sync(void) {
    fail_directory_sync = 1;
}
static int flush_fd(int fd, long operation) {
    if (fail_directory_sync) {
        struct stat info;
        if (syscall(SYS_fstat, fd, &info) == 0 && S_ISDIR(info.st_mode) && relevant(state(), fd)) {
            fail_directory_sync = 0;
            errno = EIO;
            return -1;
        }
    }
    int result = (int)syscall(operation, fd);
    int saved = errno;
    if (result == 0) {
        struct logger* s = enter();
        if (s) {
            struct stat info;
            if (s->fd >= 0 && relevant(s, fd) && syscall(SYS_fstat, fd, &info) == 0) {
                if (S_ISDIR(info.st_mode))
                    directory(s, fd, &info);
                else if (S_ISREG(info.st_mode))
                    file_data(s, fd, &info);
            }
            leave(s);
        }
    }
    errno = saved;
    return result;
}
int fsync(int fd) {
    return flush_fd(fd, SYS_fsync);
}
int fdatasync(int fd) {
    return flush_fd(fd, SYS_fdatasync);
}
static void created(int fd) {
    struct logger* s = enter();
    if (s) {
        struct stat info;
        if (s->fd >= 0 && relevant(s, fd) && syscall(SYS_fstat, fd, &info) == 0) {
            begin(s, "create", &info);
            finish(s);
        }
        leave(s);
    }
}
static int opening(int parent, const char* path, int flags, mode_t mode) {
    struct stat previous;
    int absent = (flags & O_CREAT) &&
                 syscall(SYS_newfstatat, parent, path, &previous, AT_SYMLINK_NOFOLLOW) < 0 &&
                 errno == ENOENT;
    int result = (int)syscall(SYS_openat, parent, path, flags, mode);
    int saved = errno;
    if (result >= 0 && absent)
        created(result);
    errno = saved;
    return result;
}
#define OPEN_BODY(parent)                                                                          \
    mode_t mode = 0;                                                                               \
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {                                   \
        va_list args;                                                                              \
        va_start(args, flags);                                                                     \
        mode = va_arg(args, mode_t);                                                               \
        va_end(args);                                                                              \
    }                                                                                              \
    return opening(parent, path, flags, mode)
int open(const char* path, int flags, ...) {
    OPEN_BODY(AT_FDCWD);
}
int open64(const char* path, int flags, ...) {
    OPEN_BODY(AT_FDCWD);
}
int openat(int parent, const char* path, int flags, ...) {
    OPEN_BODY(parent);
}
int openat64(int parent, const char* path, int flags, ...) {
    OPEN_BODY(parent);
}
int creat(const char* path, mode_t mode) {
    return opening(AT_FDCWD, path, O_CREAT | O_WRONLY | O_TRUNC, mode);
}
int creat64(const char* path, mode_t mode) {
    return creat(path, mode);
}
int mkdirat(int parent, const char* path, mode_t mode) {
    int result = (int)syscall(SYS_mkdirat, parent, path, mode);
    int saved = errno;
    if (result == 0) {
        int fd = (int)syscall(
            SYS_openat, parent, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW, 0);
        if (fd >= 0) {
            created(fd);
            syscall(SYS_close, fd);
        }
    }
    errno = saved;
    return result;
}
int mkdir(const char* path, mode_t mode) {
    return mkdirat(AT_FDCWD, path, mode);
}
