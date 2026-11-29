#include "nexus/utils/atomic_write.hpp"

#include <atomic>
#include <cerrno>
#include <filesystem>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace nexus::utils {

namespace {

// Writes all of `data`, retrying short writes; false with errno set on failure.
bool write_all(int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t n = ::write(fd, data.data(), data.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

// Follows `path` through symlinks, dangling ones included: the file belongs where the last link points.
std::filesystem::path resolve_links(const std::string& path) {
    std::error_code ec;
    std::filesystem::path target = path;
    // 40 hops is the kernel's own limit; a longer chain is a loop.
    for (int hops = 0; hops < 40 && std::filesystem::is_symlink(target, ec); ++hops) {
        const std::filesystem::path next = std::filesystem::read_symlink(target, ec);
        if (ec) break;
        // A relative link is relative to the folder the link sits in.
        if (next.is_relative()) {
            target = target.parent_path() / next;
        } else {
            target = next;
        }
    }
    return target;
}

}  // namespace

Status write_file_atomically(const std::string& path, std::string_view contents) {
    const std::string what = "can't write " + path;
    // Work next to the real file, so rename() replaces it instead of turning a symlinked file into a plain one.
    const std::filesystem::path target = resolve_links(path);
    std::error_code ec;
    if (std::filesystem::is_symlink(target, ec)) return Status::from_errno(what, ELOOP);

    // pid plus a counter: unique among running processes and among threads of this one.
    static std::atomic<unsigned> counter{0};
    const std::string temp = target.string() + ".tmp-" + std::to_string(::getpid()) + "-" + std::to_string(counter++);

    // Create the temp no wider than the old file, so other users never get a window to open it.
    struct stat old {};
    const bool existed = ::stat(target.c_str(), &old) == 0;
    const mode_t mode = existed ? (old.st_mode & 07777) : 0666;  // 0666: a new file gets the umask's mode

    ::unlink(temp.c_str());  // only a dead process that had our pid can have left this name behind
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0) return Status::from_errno(what, errno);

    int err = 0;
    // The umask may have narrowed the create mode; the new file keeps the old bits exactly.
    if (existed && ::fchmod(fd, mode) != 0) err = errno;
    if (err == 0 && !write_all(fd, contents)) err = errno;
    // Without fsync some filesystems can show the renamed file empty after a crash; saves are rare, so it's cheap.
    if (err == 0 && ::fsync(fd) != 0) err = errno;
    if (::close(fd) != 0 && err == 0) err = errno;
    if (err == 0 && ::rename(temp.c_str(), target.c_str()) != 0) err = errno;
    if (err != 0) {
        ::unlink(temp.c_str());
        return Status::from_errno(what, err);
    }
    return {};
}

}  // namespace nexus::utils
