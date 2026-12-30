// SPDX-License-Identifier: Apache-2.0
// POSIX file-system layer. read_file_bounded / write_file_atomic / mkdirs are
// the former src/common/util.cpp bodies, moved unchanged (C-08).
#if !defined(_WIN32)

#include "platform/fspath.hpp"

#include <cerrno>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fidenne::platform {

struct InstanceLock::Impl {
    int fd = -1;
    ~Impl() { if (fd >= 0) ::close(fd); }
};

InstanceLock::InstanceLock() = default;
InstanceLock::~InstanceLock() = default;

bool InstanceLock::take(const std::string& path, bool* busy) {
    if (busy) *busy = false;
    if (impl_) return false;
    auto impl = std::make_unique<Impl>();
    impl->fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (impl->fd < 0) return false;
    if (::flock(impl->fd, LOCK_EX | LOCK_NB) != 0) {
        int e = errno;
        if (e == EWOULDBLOCK && busy) *busy = true;
        return false;   // impl closes the descriptor; the lock file is never deleted
    }
    impl_ = std::move(impl);
    return true;
}

std::optional<PathInfo> stat_path(const std::string& path, bool follow) {
    struct stat st{};
    if ((follow ? ::stat(path.c_str(), &st) : ::lstat(path.c_str(), &st)) != 0) return std::nullopt;
    PathInfo i;
    i.is_dir = S_ISDIR(st.st_mode);
    i.is_regular = S_ISREG(st.st_mode);
    i.is_link = S_ISLNK(st.st_mode);
    i.size = uint64_t(st.st_size);
    i.mtime_sec = int64_t(st.st_mtime);
    return i;
}

bool exists(const std::string& path) { return ::access(path.c_str(), F_OK) == 0; }
bool remove_file(const std::string& path) { return ::unlink(path.c_str()) == 0; }
bool remove_dir(const std::string& path) { return ::rmdir(path.c_str()) == 0; }
bool rename_replace(const std::string& from, const std::string& to) { return ::rename(from.c_str(), to.c_str()) == 0; }

bool list_dir(const std::string& path, std::vector<DirEntry>& out, size_t* skipped) {
    if (skipped) *skipped = 0;
    DIR* d = ::opendir(path.c_str());
    if (!d) return false;
    while (dirent* e = ::readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        DirEntry de;
        de.name = n;
        struct stat st{};
        if (::fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
            de.is_dir = S_ISDIR(st.st_mode);
            de.is_regular = S_ISREG(st.st_mode);
            de.is_link = S_ISLNK(st.st_mode);
        }
        out.push_back(std::move(de));
    }
    ::closedir(d);
    return true;
}

std::optional<std::vector<uint8_t>> read_file_bounded(const std::string& path, size_t max) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::nullopt;
    struct stat st{};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || size_t(st.st_size) > max) { ::close(fd); return std::nullopt; }
    std::vector<uint8_t> b(size_t(st.st_size));
    size_t off = 0;
    while (off < b.size()) {
        ssize_t r = ::read(fd, b.data() + off, b.size() - off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { ::close(fd); return std::nullopt; }
        off += size_t(r);
    }
    ::close(fd);
    return b;
}

bool write_file_atomic(const std::string& path, const uint8_t* p, size_t n, int mode) {
    std::string tmp = path + ".tmp" + std::to_string(::getpid());
    // A stale or planted temp file (wrong mode, symlink) must never be reused or followed:
    // remove it (a symlink is removed, not its target), then create it exclusively.
    ::unlink(tmp.c_str());
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) return false;
    if (::fchmod(fd, mode) != 0) { ::close(fd); ::unlink(tmp.c_str()); return false; }   // umask-proof, before any data
    size_t off = 0;
    while (off < n) {
        ssize_t w = ::write(fd, p + off, n - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { ::close(fd); ::unlink(tmp.c_str()); return false; }
        off += size_t(w);
    }
    // A real fsync failure (EIO, ENOSPC) fails the write. EINVAL/ENOTSUP mean the filesystem
    // has no fsync (some FUSE/SMB mounts): nothing more can be done, so that is not an error.
    if (::fsync(fd) != 0 && errno != EINVAL && errno != ENOTSUP) { ::close(fd); ::unlink(tmp.c_str()); return false; }
    ::close(fd);
    if (::rename(tmp.c_str(), path.c_str()) != 0) { ::unlink(tmp.c_str()); return false; }
    // Make the rename durable. Best effort: not every filesystem supports fsync on a directory.
    size_t slash = path.rfind('/');
    std::string dir = slash == std::string::npos ? "." : (slash == 0 ? "/" : path.substr(0, slash));
    int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) { ::fsync(dfd); ::close(dfd); }
    return true;
}

bool mkdirs(const std::string& path, int mode) {
    if (path.empty()) return false;
    std::string cur;
    size_t i = 0;
    if (path[0] == '/') { cur = "/"; i = 1; }
    while (i <= path.size()) {
        size_t j = path.find('/', i);
        if (j == std::string::npos) j = path.size();
        if (j > i) {
            cur += path.substr(i, j - i);
            if (::mkdir(cur.c_str(), mode) != 0 && errno != EEXIST) return false;
            cur += "/";
        }
        i = j + 1;
    }
    return true;
}

FILE* fopen_utf8(const std::string& path, const char* mode) { return std::fopen(path.c_str(), mode); }

bool private_to_user(const std::string& path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) return false;
    return st.st_uid == ::geteuid() && (st.st_mode & 077) == 0;
}

std::string temp_dir() {
    const char* t = std::getenv("TMPDIR");
    std::string d = (t && *t) ? t : "/tmp";
    while (d.size() > 1 && d.back() == '/') d.pop_back();
    return d;
}

} // namespace fidenne::platform

#endif
