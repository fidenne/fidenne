// SPDX-License-Identifier: Apache-2.0
// File operations for the indexer and administrator. Directory descriptors
// refer to opened objects. fdopendir transfers the descriptor on success.
#pragma once
#include <string>
#include <ctime>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <cstdio>
namespace fileops {
using ::stat;
using FileStat = struct ::stat;
using ::lstat;
using ::fstat;
using ::fstatat;
using ::open;
using ::openat;
using ::close;
using ::access;
using ::pread;
using ::read;
using ::statvfs;
inline void test_crash() { ::raise(SIGKILL); }
inline void utc_tm(time_t t, struct tm* out) { ::gmtime_r(&t, out); }
inline void private_file(FILE* f, const std::string&) { ::fchmod(fileno(f), 0600); }
inline bool sync_file(FILE* f) { return ::fsync(fileno(f)) == 0 || errno == EINVAL || errno == ENOTSUP; }
inline bool sync_dir(const std::string& dir) {
    int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
}
inline bool writable_if_present(const std::string& path) {
    return ::access(path.c_str(), R_OK | W_OK) == 0 || errno == ENOENT;
}
using ::realpath;
using ::unlink;
using ::rename;
using ::chmod;
using ::fopen;
}
#else
#include "platform/fspath.hpp"
#include <winsock2.h>
#include "platform/win_internal.hpp"
#include <io.h>
#include <fcntl.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>
#include <process.h>
using ssize_t = intptr_t;
constexpr int PATH_MAX = 32768 * 3 + 1;
constexpr int O_CLOEXEC = _O_NOINHERIT, O_DIRECTORY = 0x100000, O_NOFOLLOW = 0x200000;
constexpr int F_OK = 0, R_OK = 4, X_OK = 1, AT_SYMLINK_NOFOLLOW = 1;
constexpr unsigned char DT_UNKNOWN = 0, DT_DIR = 4, DT_REG = 8, DT_LNK = 10;
inline bool S_ISDIR(int t) { return t == DT_DIR; }
inline bool S_ISREG(int t) { return t == DT_REG; }
inline bool S_ISLNK(int t) { return t == DT_LNK; }
namespace fileops {
namespace fs = fidenne::platform;
struct FileStat {
    uint64_t st_dev, st_ino;
    int64_t st_size, st_mtime;
    struct { int64_t tv_sec, tv_nsec; } st_mtim;
    int st_mode;
};
inline int failed(DWORD e) {
    errno = e == ERROR_ACCESS_DENIED ? EACCES :
            e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? ENOENT : EIO;
    return -1;
}
inline HANDLE handle(int fd) { return reinterpret_cast<HANDLE>(_get_osfhandle(fd)); }
inline unsigned char type(DWORD a) {
    return a & FILE_ATTRIBUTE_REPARSE_POINT ? DT_LNK : a & FILE_ATTRIBUTE_DIRECTORY ? DT_DIR : DT_REG;
}
inline int info(HANDLE h, FileStat* s, bool follow) {
    BY_HANDLE_FILE_INFORMATION i{};
    if (!GetFileInformationByHandle(h, &i)) return failed(GetLastError());
    s->st_dev = i.dwVolumeSerialNumber;
    s->st_ino = uint64_t(i.nFileIndexHigh) << 32 | i.nFileIndexLow;
    s->st_mode = type(i.dwFileAttributes & (follow ? ~FILE_ATTRIBUTE_REPARSE_POINT : ~0u));
    s->st_size = int64_t(i.nFileSizeHigh) << 32 | i.nFileSizeLow;
    auto t = (int64_t(i.ftLastWriteTime.dwHighDateTime) << 32 | i.ftLastWriteTime.dwLowDateTime) - 116444736000000000LL;
    s->st_mtime = t / 10000000;
    s->st_mtim = {s->st_mtime, t % 10000000 * 100};
    return 0;
}
inline HANDLE acquire(const char* path, DWORD access, bool follow) {
    return CreateFileW(fs::win_path(path).c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT), nullptr);
}
inline int query(const char* path, FileStat* s, bool follow) {
    HANDLE h = acquire(path, FILE_READ_ATTRIBUTES, follow);
    if (h == INVALID_HANDLE_VALUE) return failed(GetLastError());
    int rc = info(h, s, follow);
    CloseHandle(h);
    return rc;
}
inline int stat(const char* p, FileStat* s) { return query(p, s, true); }
inline int lstat(const char* p, FileStat* s) { return query(p, s, false); }
inline int fstat(int fd, FileStat* s) { return info(handle(fd), s, true); }
inline std::optional<std::string> final_path(HANDLE h) {
    std::wstring buf(32768, 0);
    DWORD n = GetFinalPathNameByHandleW(h, buf.data(), DWORD(buf.size()), FILE_NAME_NORMALIZED);
    if (!n || n >= buf.size()) return {};
    buf.resize(n);
    auto u = fs::narrow(buf);
    if (!u) return {};
    auto p = fs::pathstr_detail::win_plain(*u);
    std::replace(p.begin(), p.end(), '\\', '/');
    if (!fs::is_absolute_path(p)) return {};
    return p;
}
inline char* realpath(const char* p, char* out) {
    HANDLE h = acquire(p, FILE_READ_ATTRIBUTES, true);
    if (h == INVALID_HANDLE_VALUE) { failed(GetLastError()); return nullptr; }
    auto path = final_path(h);
    CloseHandle(h);
    if (!path || path->size() >= PATH_MAX) { errno = EIO; return nullptr; }
    return std::strcpy(out, path->c_str());
}
inline int open(const char* path, int flags) {
    if (!(flags & O_DIRECTORY)) return _wopen(fs::win_path(path).c_str(), _O_BINARY | _O_RDONLY | _O_NOINHERIT);
    bool follow = !(flags & O_NOFOLLOW);
    HANDLE h = acquire(path, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, follow);
    if (h == INVALID_HANDLE_VALUE) return failed(GetLastError());
    FileStat s{};
    if (info(h, &s, follow) || !S_ISDIR(s.st_mode)) { CloseHandle(h); errno = ENOTDIR; return -1; }
    int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDONLY | _O_BINARY | _O_NOINHERIT);
    if (fd < 0) CloseHandle(h);
    return fd;
}
inline int read(int fd, void* p, size_t n) { return _read(fd, p, unsigned(std::min<size_t>(n, INT_MAX))); }
inline int close(int fd) { return _close(fd); }
inline int openat(int fd, const char* name, int flags) {
    // The caller rechecks the final path of the returned handle before enumeration.
    auto base = final_path(handle(fd));
    if (!base) { errno = EIO; return -1; }
    return fileops::open((*base + "/" + name).c_str(), flags);
}
inline int fstatat(int fd, const char* name, FileStat* s, int flags) {
    auto base = final_path(handle(fd));
    return base ? query((*base + "/" + name).c_str(), s, !flags) : -1;
}
inline int access(const char* p, int mode) {
    if (mode == F_OK) return fs::exists(p) ? 0 : -1;
    int fd = fileops::open(p, mode == R_OK ? O_RDONLY : O_DIRECTORY);
    return fd < 0 ? -1 : _close(fd);
}
// Each probe and stream opens its own descriptor and reads it serially.
inline int pread(int fd, void* p, size_t n, int64_t offset) {
    if (_lseeki64(fd, offset, SEEK_SET) < 0) return -1;
    return _read(fd, p, unsigned(std::min<size_t>(n, INT_MAX)));
}
inline FILE* fopen(const char* p, const char* mode) { return fs::fopen_utf8(p, mode); }
inline int unlink(const char* p) { return fs::remove_file(p) ? 0 : -1; }
inline int rename(const char* a, const char* b) { return fs::rename_replace(a,b) ? 0 : -1; }
inline int chmod(const char* p, int mode) {
    if (mode != 0600) return -1;
    fs::win::PrivateSa sa(fs::win::SdKind::File);
    if (!sa.ok()) return -1;
    HANDLE h = acquire(p, WRITE_DAC | READ_CONTROL, false);
    if (h == INVALID_HANDLE_VALUE) return -1;
    PACL acl = nullptr;
    BOOL present = FALSE, defaulted = FALSE;
    bool ok = fs::win::handle_owner_is_user(h, SE_FILE_OBJECT) &&
              GetSecurityDescriptorDacl(sa.get()->lpSecurityDescriptor, &present, &acl, &defaulted) &&
              present && acl && SetSecurityInfo(h, SE_FILE_OBJECT,
                  DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                  nullptr, nullptr, acl, nullptr) == ERROR_SUCCESS;
    CloseHandle(h);
    return ok ? 0 : -1;
}
inline void test_crash() { std::_Exit(1); }
inline void utc_tm(time_t t, struct tm* out) { ::gmtime_s(out, &t); }
inline void private_file(FILE*, const std::string& path) { fileops::chmod(path.c_str(), 0600); }
inline bool sync_file(FILE* f) { return _commit(_fileno(f)) == 0; }
inline bool sync_dir(const std::string&) { return true; } // no directory flush on Windows
inline bool writable_if_present(const std::string& path) {
    HANDLE h = CreateFileW(fs::win_path(path).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    CloseHandle(h);
    return true;
}
} // namespace fileops

struct dirent { const char* d_name; unsigned char d_type; };
struct DIR {
    int fd;
    alignas(FILE_ID_BOTH_DIR_INFO) unsigned char buf[65536];
    FILE_ID_BOTH_DIR_INFO* next = nullptr;
    std::string name;
    dirent entry;
};
inline DIR* fdopendir(int fd) {
    auto d = new (std::nothrow) DIR;
    if (d) d->fd = fd;
    return d;
}
inline DIR* opendir(const char* p) {
    int fd = fileops::open(p, O_DIRECTORY);
    if (fd < 0) return nullptr;
    DIR* d = fdopendir(fd);
    if (!d) _close(fd);
    return d;
}
inline int dirfd(DIR* d) { return d->fd; }
inline void closedir(DIR* d) { _close(d->fd); delete d; }
inline dirent* readdir(DIR* d) {
    for (;;) {
        if (!d->next) {
            if (!GetFileInformationByHandleEx(fileops::handle(d->fd), FileIdBothDirectoryInfo, d->buf, sizeof d->buf)) {
                DWORD err = GetLastError();
                if (err == ERROR_NO_MORE_FILES) errno = 0;
                else fileops::failed(err);
                return nullptr;
            }
            d->next = reinterpret_cast<FILE_ID_BOTH_DIR_INFO*>(d->buf);
        }
        auto* e = d->next;
        d->next = e->NextEntryOffset ? reinterpret_cast<FILE_ID_BOTH_DIR_INFO*>(
            reinterpret_cast<unsigned char*>(e) + e->NextEntryOffset) : nullptr;
        auto name = fileops::fs::narrow({e->FileName, e->FileNameLength / sizeof(wchar_t)});
        if (!name) continue;
        d->name = std::move(*name);
        d->entry = {d->name.c_str(), fileops::type(e->FileAttributes)};
        return &d->entry;
    }
}
inline void usleep(unsigned us) { Sleep((us + 999) / 1000); }
struct statvfs { uint64_t f_bavail, f_frsize; };
inline int statvfs(const char* p, struct statvfs* s) {
    ULARGE_INTEGER bytes{};
    if (!GetDiskFreeSpaceExW(fileops::fs::win_path(p).c_str(), &bytes, nullptr, nullptr)) return -1;
    *s = {bytes.QuadPart, 1};
    return 0;
}
namespace fileops { using ::statvfs; }
struct utsname { const char* machine = "x86_64"; const char* release = "Windows"; };
inline void uname(utsname*) {}
#endif
