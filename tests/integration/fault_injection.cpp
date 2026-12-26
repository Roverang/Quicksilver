// Preloaded into the server to make its log I/O fail or to kill it at an exact
// point. The server uses pwrite and fdatasync only for the write-ahead log.
//
// Calls are counted from 1, separately for the two functions. Configured by
// environment variables, all optional:
//
//   QS_KILL_AT_WRITE=n       SIGKILL during write n, after QS_KILL_WRITE_PERCENT
//                            percent of its data
//   QS_KILL_BEFORE_SYNC=n    SIGKILL just before sync n
//   QS_KILL_AFTER_SYNC=n     SIGKILL just after sync n has succeeded
//   QS_FAIL_SYNC=n           sync n fails with EIO
//   QS_SYNC_DELAY_MS=ms      every sync takes at least this long
//   QS_SYNCED_SIZE_FILE=path after each sync, holds the file size it covered

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdlib>

namespace {

long setting(const char* name) {
    const char* value = std::getenv(name);
    return value == nullptr ? 0 : std::atol(value);
}

void record_synced_size(int fd) {
    const char* path = std::getenv("QS_SYNCED_SIZE_FILE");
    struct stat info {};
    if (path == nullptr || ::fstat(fd, &info) != 0) {
        return;
    }
    static const int out = ::open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    const long long size = info.st_size;
    ::syscall(SYS_pwrite64, out, &size, sizeof size, 0);
}

}  // namespace

extern "C" ssize_t pwrite(int fd, const void* data, size_t size, off_t offset) {
    static long calls = 0;
    if (++calls == setting("QS_KILL_AT_WRITE")) {
        const size_t part = size * static_cast<size_t>(setting("QS_KILL_WRITE_PERCENT")) / 100;
        ::syscall(SYS_pwrite64, fd, data, part, offset);
        ::raise(SIGKILL);
    }
    return ::syscall(SYS_pwrite64, fd, data, size, offset);
}

extern "C" int fdatasync(int fd) {
    static long calls = 0;
    ++calls;
    if (calls == setting("QS_KILL_BEFORE_SYNC")) {
        ::raise(SIGKILL);
    }
    if (calls == setting("QS_FAIL_SYNC")) {
        errno = EIO;
        return -1;
    }
    if (const long delay = setting("QS_SYNC_DELAY_MS")) {
        ::usleep(static_cast<useconds_t>(delay * 1000));
    }
    const long result = ::syscall(SYS_fdatasync, fd);
    if (result == 0) {
        record_synced_size(fd);
        if (calls == setting("QS_KILL_AFTER_SYNC")) {
            ::raise(SIGKILL);
        }
    }
    return static_cast<int>(result);
}
