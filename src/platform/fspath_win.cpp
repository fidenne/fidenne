// SPDX-License-Identifier: Apache-2.0
// Windows file-system layer: UTF-16 extended-length paths, user-only DACLs
// instead of 0600/0700, atomic replace with MoveFileExW. Also holds the shared
// security and overlapped-I/O helpers of win_internal.hpp.
#if defined(_WIN32)

#include "platform/fspath.hpp"
#include "platform/win_internal.hpp"

#include <sddl.h>

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <mutex>

namespace fidenne::platform {

struct InstanceLock::Impl {
    HANDLE h = INVALID_HANDLE_VALUE;
    std::vector<HANDLE> directories;
    HANDLE settings = INVALID_HANDLE_VALUE;
    HANDLE auth = INVALID_HANDLE_VALUE;
    HANDLE library = INVALID_HANDLE_VALUE;
    std::string profile;
    bool finished = false;
    ~Impl() {
        if (library != INVALID_HANDLE_VALUE) CloseHandle(library);
        if (auth != INVALID_HANDLE_VALUE) CloseHandle(auth);
        if (settings != INVALID_HANDLE_VALUE) CloseHandle(settings);
        if (h != INVALID_HANDLE_VALUE && h != nullptr) CloseHandle(h);
        for (HANDLE d : directories) CloseHandle(d);
    }
};

InstanceLock::InstanceLock() = default;
InstanceLock::~InstanceLock() = default;

bool InstanceLock::take(const std::string& path, bool* busy) {
    if (busy) *busy = false;
    if (impl_) return false;
    std::wstring wp = win_path(path);
    if (wp.empty()) return false;
    auto impl = std::make_unique<Impl>();
    impl->h = CreateFileW(wp.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (impl->h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_SHARING_VIOLATION && busy) *busy = true;
        return false;   // the lock file is never deleted
    }
    impl_ = std::move(impl);
    return true;
}

bool widen(std::string_view utf8, std::wstring& out) {
    out.clear();
    if (utf8.empty()) return true;
    if (utf8.size() > 0x7fffffff) return false;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), int(utf8.size()), nullptr, 0);
    if (n <= 0) return false;
    out.resize(size_t(n));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), int(utf8.size()), out.data(), n) == n;
}

std::optional<std::string> narrow(std::wstring_view w) {
    if (w.empty()) return std::string();
    if (w.size() > 0x7fffffff) return std::nullopt;
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::nullopt;
    std::string s(size_t(n), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), int(w.size()), s.data(), n, nullptr, nullptr) != n)
        return std::nullopt;
    return s;
}

std::wstring win_path(const std::string& utf8) {
    if (utf8.empty() || utf8.find('\0') != std::string::npos) return {};
    std::wstring w;
    if (!widen(utf8, w)) return {};
    std::replace(w.begin(), w.end(), L'/', L'\\');
    if (w.rfind(L"\\\\?\\", 0) == 0) return w;   // already extended-length: used verbatim
    // GetFullPathNameW strips trailing dots and spaces from path components.
    // For already-absolute drive/UNC paths with no "." or ".." component, if any
    // component ends in '.' or ' ', bypass GetFullPathNameW and add \\?\ directly.
    {
        const bool is_drive = w.size() >= 3 &&
            ((w[0] >= L'A' && w[0] <= L'Z') || (w[0] >= L'a' && w[0] <= L'z')) &&
            w[1] == L':' && w[2] == L'\\';
        const bool is_unc = w.size() >= 5 && w[0] == L'\\' && w[1] == L'\\' &&
            w[2] != L'\\' && w[2] != L'.' && w[2] != L'?';
        if (is_drive || is_unc) {
            bool bad_dot = false;
            bool has_trailing = false;
            const size_t start = is_drive ? 3 : 2;
            size_t i = start;
            while (i < w.size()) {
                while (i < w.size() && w[i] == L'\\') ++i;
                size_t j = i;
                while (j < w.size() && w[j] != L'\\') ++j;
                if (j > i) {
                    std::wstring_view comp(w.data() + i, j - i);
                    if (comp == L"." || comp == L"..") { bad_dot = true; break; }
                    if (comp.back() == L'.' || comp.back() == L' ') has_trailing = true;
                }
                i = j;
            }
            if (!bad_dot && has_trailing) {
                std::wstring collapsed = is_drive ? w.substr(0, 3) : L"\\\\";
                bool prev_sep = true;
                for (size_t k = start; k < w.size(); ++k) {
                    if (w[k] == L'\\') {
                        if (!prev_sep) collapsed.push_back(L'\\');
                        prev_sep = true;
                    } else {
                        collapsed.push_back(w[k]);
                        prev_sep = false;
                    }
                }
                if (is_unc) return L"\\\\?\\UNC\\" + collapsed.substr(2);
                return L"\\\\?\\" + collapsed;
            }
        }
    }
    // Relative -> absolute, "." / ".." resolved, separators collapsed. The wide
    // version is not limited to MAX_PATH.
    DWORD n = GetFullPathNameW(w.c_str(), 0, nullptr, nullptr);
    if (n == 0) return {};
    std::wstring full(n, L'\0');
    DWORD m = GetFullPathNameW(w.c_str(), n, full.data(), nullptr);
    if (m == 0 || m >= n) return {};
    full.resize(m);
    if (full.rfind(L"\\\\.\\", 0) == 0) return full;                  // device namespace (\\.\pipe\x, NUL)
    if (full.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + full.substr(2);
    return L"\\\\?\\" + full;
}

namespace {

constexpr ULONGLONG kEpochDiff100ns = 116444736000000000ULL;   // 1601-01-01 -> 1970-01-01

int64_t filetime_unix(const FILETIME& ft) {
    ULONGLONG v = (ULONGLONG(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    if (v < kEpochDiff100ns) return 0;
    return int64_t((v - kEpochDiff100ns) / 10000000ULL);
}

bool is_link_tag(DWORD tag) { return tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT; }

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE x) : h(x) {}
    ~Handle() { if (h != INVALID_HANDLE_VALUE && h != nullptr) CloseHandle(h); }
    bool ok() const { return h != INVALID_HANDLE_VALUE && h != nullptr; }
};

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

} // namespace

namespace {
// Reject aliases and redirection. Inspect the opened object, never a separate stat.
bool existing_object(HANDLE h, const std::wstring& path, bool directory) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (h == INVALID_HANDLE_VALUE || GetFileType(h) != FILE_TYPE_DISK ||
        !GetFileInformationByHandle(h, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory ||
        (!directory && info.nNumberOfLinks != 1)) return false;
    std::wstring final_path(path.size() + 1, L'\0');
    DWORD n = GetFinalPathNameByHandleW(h, final_path.data(), DWORD(final_path.size()), FILE_NAME_NORMALIZED);
    if (!n || n != path.size()) return false;
    final_path.resize(n);
    return CompareStringOrdinal(path.data(), int(n), final_path.data(), int(n), TRUE) == CSTR_EQUAL;
}
} // namespace

bool InstanceLock::take_existing_profile(const std::string& dir) {
    if (impl_ || !pathstr_detail::drive_abs(dir) || dir.size() <= 3 ||
        dir.find('\0') != std::string::npos || dir.find(':', 2) != std::string::npos ||
        pathstr_detail::has_dot_component(dir, true) || pathstr_detail::win_sep(dir.back())) return false;
    std::wstring plain;
    if (!widen(dir, plain)) return false;
    std::replace(plain.begin(), plain.end(), L'/', L'\\');
    if (plain.find(L"\\\\") != std::wstring::npos || GetDriveTypeW(plain.substr(0, 3).c_str()) != DRIVE_FIXED) return false;
    const auto wp = win_path(dir);
    if (wp != L"\\\\?\\" + plain) return false;
    auto state = std::make_unique<Impl>();
    for (size_t i = 7; i < wp.size();) {
        const auto end = wp.find(L'\\', i);
        const auto part = wp.substr(0, end);
        const bool last = end == std::wstring::npos;
        Handle d(CreateFileW(part.c_str(), FILE_READ_ATTRIBUTES | (last ? READ_CONTROL : 0),
                             FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!existing_object(d.h, part, true) || (last && !win::handle_owner_is_user(d.h, SE_FILE_OBJECT))) return false;
        state->directories.push_back(d.h);
        d.h = INVALID_HANDLE_VALUE;
        if (last) break;
        i = end + 1;
    }
    const auto lock = wp + L"\\core.lock";
    state->h = CreateFileW(lock.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (!existing_object(state->h, lock, false) || !win::handle_owner_is_user(state->h, SE_FILE_OBJECT)) return false;
    state->profile = dir;
    impl_ = std::move(state);
    return true;
}

std::optional<std::vector<uint8_t>> InstanceLock::read_existing_settings(const std::string& path, size_t limit) {
    if (!impl_ || impl_->profile.empty() || impl_->finished || impl_->settings != INVALID_HANDLE_VALUE ||
        path != impl_->profile + "/settings.json") return std::nullopt;
    const auto wp = win_path(path);
    Handle file(CreateFileW(wp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    LARGE_INTEGER length{};
    if (!existing_object(file.h, wp, false) || !win::handle_private_to_user(file.h, SE_FILE_OBJECT) ||
        !GetFileSizeEx(file.h, &length) || length.QuadPart <= 0 || uint64_t(length.QuadPart) > limit ||
        length.HighPart != 0) return std::nullopt;
    std::vector<uint8_t> data(length.LowPart);
    DWORD got = 0;
    if (!ReadFile(file.h, data.data(), length.LowPart, &got, nullptr) || got != length.LowPart) return std::nullopt;
    impl_->settings = file.h;
    file.h = INVALID_HANDLE_VALUE;
    return data;
}

bool InstanceLock::holds_clean_database(const std::string& path) const {
    if (!impl_ || impl_->finished || impl_->profile.empty() ||
        impl_->auth == INVALID_HANDLE_VALUE || impl_->library == INVALID_HANDLE_VALUE ||
        (path != impl_->profile + "/auth.db" && path != impl_->profile + "/library.db")) return false;
    // Immutable SQLite reads ignore recovery files. They must be positively absent.
    const auto file = win_path(path);
    if (file.empty()) return false;
    for (auto suffix : {L"-wal", L"-shm", L"-journal", L".restore"}) {
        if (GetFileAttributesW((file + suffix).c_str()) != INVALID_FILE_ATTRIBUTES ||
            GetLastError() != ERROR_FILE_NOT_FOUND) return false;
    }
    return true;
}

std::optional<InstanceLock::ProfileFiles> InstanceLock::pin_existing_files() {
    if (!impl_ || impl_->finished || impl_->directories.empty() || impl_->settings == INVALID_HANDLE_VALUE ||
        impl_->auth != INVALID_HANDLE_VALUE || impl_->library != INVALID_HANDLE_VALUE) return std::nullopt;
    auto pin_db = [&](const std::string& path, HANDLE& target) {
        const auto wp = win_path(path);
        Handle file(CreateFileW(wp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!existing_object(file.h, wp, false) || !win::handle_private_to_user(file.h, SE_FILE_OBJECT)) return false;
        // SQLite reports "delete" for an immutable connection. Check WAL format on the pinned file.
        unsigned char header[20]{};
        DWORD got = 0;
        if (!ReadFile(file.h, header, sizeof header, &got, nullptr) || got != sizeof header ||
            std::memcmp(header, "SQLite format 3", 16) || header[18] != 2 || header[19] != 2) return false;
        target = file.h;
        file.h = INVALID_HANDLE_VALUE;
        return true;
    };
    const auto auth = impl_->profile + "/auth.db", library = impl_->profile + "/library.db";
    if (!pin_db(auth, impl_->auth) || !pin_db(library, impl_->library) ||
        !holds_clean_database(auth) || !holds_clean_database(library)) return std::nullopt;
    ProfileFiles ids{};
    size_t n = 0;
    for (HANDLE h : {impl_->directories.back(), impl_->h, impl_->settings, impl_->auth, impl_->library}) {
        FILE_ID_INFO info{};
        if (!GetFileInformationByHandleEx(h, FileIdInfo, &info, sizeof info)) return std::nullopt;
        auto& id = ids[n++];
        std::memcpy(id.data(), &info.VolumeSerialNumber, 8);
        std::memcpy(id.data() + 8, info.FileId.Identifier, 16);
        if (std::all_of(id.begin() + 8, id.end(), [](uint8_t b) { return b == 0; })) return std::nullopt;
    }
    return ids;
}

void InstanceLock::finish_existing_startup() {
    if (!impl_ || impl_->settings == INVALID_HANDLE_VALUE) return;
    CloseHandle(impl_->settings);
    impl_->settings = INVALID_HANDLE_VALUE;
    impl_->finished = true;
}

std::optional<PathInfo> stat_path(const std::string& path, bool follow) {
    std::wstring wp = win_path(path);
    if (wp.empty()) return std::nullopt;
    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT);
    Handle h(CreateFileW(wp.c_str(), FILE_READ_ATTRIBUTES, kShareAll, nullptr, OPEN_EXISTING, flags, nullptr));
    if (!h.ok()) return std::nullopt;
    BY_HANDLE_FILE_INFORMATION bi{};
    if (!GetFileInformationByHandle(h.h, &bi)) return std::nullopt;
    PathInfo i;
    i.is_dir = (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!follow && (bi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        FILE_ATTRIBUTE_TAG_INFO ti{};
        if (GetFileInformationByHandleEx(h.h, FileAttributeTagInfo, &ti, sizeof ti) && is_link_tag(ti.ReparseTag)) {
            i.is_link = true;
            i.is_dir = false;
        }
    }
    i.is_regular = !i.is_dir && !i.is_link && GetFileType(h.h) == FILE_TYPE_DISK;
    i.size = (uint64_t(bi.nFileSizeHigh) << 32) | bi.nFileSizeLow;
    i.mtime_sec = filetime_unix(bi.ftLastWriteTime);
    return i;
}

bool exists(const std::string& path) {
    std::wstring wp = win_path(path);
    return !wp.empty() && GetFileAttributesW(wp.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool remove_file(const std::string& path) {
    std::wstring wp = win_path(path);
    if (wp.empty()) return false;
    DWORD a = GetFileAttributesW(wp.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return false;
    if (a & FILE_ATTRIBUTE_DIRECTORY) {
        // A directory symlink or junction is removed as a link; a real directory never.
        if (!(a & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
        return RemoveDirectoryW(wp.c_str()) != 0;
    }
    return DeleteFileW(wp.c_str()) != 0;
}

bool remove_dir(const std::string& path) {
    std::wstring wp = win_path(path);
    return !wp.empty() && RemoveDirectoryW(wp.c_str()) != 0;
}

bool rename_replace(const std::string& from, const std::string& to) {
    std::wstring a = win_path(from), b = win_path(to);
    if (a.empty() || b.empty()) return false;
    // A scanner or indexer can hold the target open for a moment without
    // FILE_SHARE_DELETE: retry briefly before giving up.
    for (int i = 0; i < 5; ++i) {
        if (MoveFileExW(a.c_str(), b.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        DWORD e = GetLastError();
        if (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED && e != ERROR_LOCK_VIOLATION) return false;
        DWORD ta = GetFileAttributesW(b.c_str());
        if (ta != INVALID_FILE_ATTRIBUTES && (ta & FILE_ATTRIBUTE_DIRECTORY)) return false;   // never over a directory
        Sleep(10);
    }
    return false;
}

bool mkdirs(const std::string& path, int mode) {
    std::wstring wp = win_path(path);
    if (wp.empty()) return false;
    while (wp.size() > 7 && wp.back() == L'\\') wp.pop_back();
    size_t root;
    if (wp.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        size_t s1 = wp.find(L'\\', 8);
        if (s1 == std::wstring::npos) return false;
        size_t s2 = wp.find(L'\\', s1 + 1);
        root = s2 == std::wstring::npos ? wp.size() : s2 + 1;
    } else if (wp.size() >= 6 && wp[5] == L':') {
        root = 7;   // "\\?\C:\"
    } else {
        return false;
    }
    bool priv = private_mode(mode);
    win::PrivateSa sa(win::SdKind::Dir);
    if (priv && !sa.ok()) return false;   // fail closed: never create a private dir with a default ACL
    size_t i = root;
    while (i <= wp.size()) {
        size_t j = wp.find(L'\\', i);
        if (j == std::wstring::npos) j = wp.size();
        if (j > i) {
            std::wstring cur = wp.substr(0, j);
            if (!CreateDirectoryW(cur.c_str(), priv ? sa.get() : nullptr)) {
                DWORD a = GetFileAttributesW(cur.c_str());
                if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) return false;
            }
        }
        i = j + 1;
    }
    return true;
}

bool list_dir(const std::string& path, std::vector<DirEntry>& out, size_t* skipped) {
    if (skipped) *skipped = 0;
    std::wstring wp = win_path(path);
    if (wp.empty()) return false;
    if (wp.back() != L'\\') wp += L'\\';
    wp += L'*';
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW(wp.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    do {
        if (!std::wcscmp(fd.cFileName, L".") || !std::wcscmp(fd.cFileName, L"..")) continue;
        auto n = narrow(fd.cFileName);
        if (!n) { if (skipped) ++*skipped; continue; }
        DirEntry e;
        e.name = std::move(*n);
        e.is_link = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && is_link_tag(fd.dwReserved0);
        e.is_dir = !e.is_link && (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
        e.is_regular = !e.is_link && !e.is_dir && !(fd.dwFileAttributes & FILE_ATTRIBUTE_DEVICE);
        out.push_back(std::move(e));
    } while (FindNextFileW(h, &fd));
    DWORD e = GetLastError();
    FindClose(h);
    return e == ERROR_NO_MORE_FILES;
}

std::optional<std::vector<uint8_t>> read_file_bounded(const std::string& path, size_t max) {
    std::wstring wp = win_path(path);
    if (wp.empty()) return std::nullopt;
    Handle h(CreateFileW(wp.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!h.ok() || GetFileType(h.h) != FILE_TYPE_DISK) return std::nullopt;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h.h, &sz) || sz.QuadPart < 0 || uint64_t(sz.QuadPart) > max) return std::nullopt;
    std::vector<uint8_t> b(size_t(sz.QuadPart));
    size_t off = 0;
    while (off < b.size()) {
        DWORD want = DWORD(std::min<size_t>(b.size() - off, 1u << 30)), got = 0;
        if (!ReadFile(h.h, b.data() + off, want, &got, nullptr) || got == 0) return std::nullopt;
        off += got;
    }
    return b;
}

bool write_file_atomic(const std::string& path, const uint8_t* p, size_t n, int mode) {
    std::string tmp = path + ".tmp" + std::to_string(GetCurrentProcessId());
    std::wstring wt = win_path(tmp), wd = win_path(path);
    if (wt.empty() || wd.empty()) return false;
    bool priv = private_mode(mode);
    win::PrivateSa sa(win::SdKind::File);
    if (priv && !sa.ok()) return false;
    // A stale or planted temp (or a link at that name) is removed, never reused:
    // DeleteFileW on a symlink removes the link itself. CREATE_NEW plus
    // FILE_FLAG_OPEN_REPARSE_POINT then never follows a link created in between.
    DeleteFileW(wt.c_str());
    HANDLE h = CreateFileW(wt.c_str(), GENERIC_WRITE, 0, priv ? sa.get() : nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t off = 0;
    bool ok = true;
    while (ok && off < n) {
        DWORD want = DWORD(std::min<size_t>(n - off, 1u << 30)), put = 0;
        ok = WriteFile(h, p + off, want, &put, nullptr) && put > 0;
        off += put;
    }
    // Data on disk before the rename (the fsync analogue).
    ok = ok && FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok) { DeleteFileW(wt.c_str()); return false; }
    // MoveFileExW keeps the temp's own DACL (ReplaceFileW would copy the old
    // file's ACL and attributes, and fails when the target does not exist yet).
    // On NTFS this is one rename: readers see the old or the new file.
    if (!rename_replace(tmp, path)) { DeleteFileW(wt.c_str()); return false; }
    return true;
}

FILE* fopen_utf8(const std::string& path, const char* mode) {
    std::wstring wp = win_path(path), wm;
    if (wp.empty() || !widen(mode, wm)) return nullptr;
    return _wfsopen(wp.c_str(), wm.c_str(), _SH_DENYNO);
}

bool private_to_user(const std::string& path) {
    std::wstring wp = win_path(path);
    if (wp.empty()) return false;
    Handle h(CreateFileW(wp.c_str(), READ_CONTROL, kShareAll, nullptr, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    return h.ok() && win::handle_private_to_user(h.h, SE_FILE_OBJECT);
}

std::string temp_dir() {
    wchar_t buf[MAX_PATH + 2];
    DWORD n = GetTempPathW(MAX_PATH + 1, buf);
    if (n == 0 || n > MAX_PATH + 1) return ".";
    std::wstring w(buf, n);
    while (w.size() > 3 && (w.back() == L'\\' || w.back() == L'/')) w.pop_back();
    auto s = narrow(w);
    return s ? *s : ".";
}

// ---------------- win_internal.hpp ----------------
namespace win {

bool user_sid(std::wstring& text, std::vector<uint8_t>* bin) {
    static std::once_flag once;
    static std::wstring s_text;
    static std::vector<uint8_t> s_bin;
    std::call_once(once, [] {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return;
        DWORD len = 0;
        GetTokenInformation(tok, TokenUser, nullptr, 0, &len);
        std::vector<uint8_t> buf(len ? len : 1);
        if (len && GetTokenInformation(tok, TokenUser, buf.data(), len, &len)) {
            PSID sid = reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid;
            LPWSTR str = nullptr;
            if (ConvertSidToStringSidW(sid, &str)) {
                s_text = str;
                LocalFree(str);
                s_bin.assign(static_cast<uint8_t*>(sid), static_cast<uint8_t*>(sid) + GetLengthSid(sid));
            }
        }
        CloseHandle(tok);
    });
    if (s_text.empty()) return false;
    text = s_text;
    if (bin) *bin = s_bin;
    return true;
}

PrivateSa::PrivateSa(SdKind kind) {
    std::wstring sid;
    if (!user_sid(sid)) return;
    const wchar_t* ace = kind == SdKind::Dir ? L"(A;OICI;FA;;;" : kind == SdKind::File ? L"(A;;FA;;;" : L"(A;;GA;;;";
    std::wstring sddl = L"O:" + sid + L"D:P" + ace + sid + L")";
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd_, nullptr)) {
        sd_ = nullptr;
        return;
    }
    sa_.nLength = sizeof sa_;
    sa_.lpSecurityDescriptor = sd_;
    sa_.bInheritHandle = FALSE;
}

PrivateSa::~PrivateSa() { if (sd_) LocalFree(sd_); }

namespace {
bool sid_is_user(PSID sid) {
    std::wstring t;
    std::vector<uint8_t> me;
    return sid && IsValidSid(sid) && user_sid(t, &me) && EqualSid(sid, me.data());
}
} // namespace

bool handle_owner_is_user(HANDLE h, SE_OBJECT_TYPE type) {
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(h, type, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &sd) != ERROR_SUCCESS) return false;
    bool ok = sid_is_user(owner);
    LocalFree(sd);
    return ok;
}

bool handle_private_to_user(HANDLE h, SE_OBJECT_TYPE type) {
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(h, type, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &dacl, nullptr, &sd)
        != ERROR_SUCCESS)
        return false;
    bool ok = false;
    SECURITY_DESCRIPTOR_CONTROL ctl = 0;
    DWORD rev = 0;
    ACL_SIZE_INFORMATION si{};
    void* ace = nullptr;
    if (dacl && GetSecurityDescriptorControl(sd, &ctl, &rev) && (ctl & SE_DACL_PROTECTED) &&
        GetAclInformation(dacl, &si, sizeof si, AclSizeInformation) && si.AceCount == 1 && GetAce(dacl, 0, &ace)) {
        auto* hdr = static_cast<ACE_HEADER*>(ace);
        if (hdr->AceType == ACCESS_ALLOWED_ACE_TYPE) {
            auto* a = static_cast<ACCESS_ALLOWED_ACE*>(ace);
            ok = sid_is_user(&a->SidStart) && sid_is_user(owner);
        }
    }
    LocalFree(sd);
    return ok;
}

namespace {
bool broken(DWORD e) {
    return e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED || e == ERROR_HANDLE_EOF || e == ERROR_NO_DATA;
}
} // namespace

IoResult ov_read(HANDLE h, void* p, size_t n, size_t* got, int timeout_ms, HANDLE abort_ev) {
    *got = 0;
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return IoResult::Error;
    DWORD want = DWORD(std::min<size_t>(n, 1u << 20)), r = 0;
    IoResult res;
    if (ReadFile(h, p, want, &r, &ov)) {
        res = IoResult::Ok;
    } else {
        DWORD e = GetLastError();
        if (e != ERROR_IO_PENDING) {
            res = broken(e) ? IoResult::Eof : IoResult::Error;
        } else {
            HANDLE hs[2] = {ov.hEvent, abort_ev};
            DWORD w = WaitForMultipleObjects(abort_ev ? 2 : 1, hs, FALSE, timeout_ms < 0 ? INFINITE : DWORD(timeout_ms));
            if (w == WAIT_OBJECT_0) {
                if (GetOverlappedResult(h, &ov, &r, FALSE)) res = IoResult::Ok;
                else res = broken(GetLastError()) ? IoResult::Eof : IoResult::Error;
            } else {
                // Cancel and wait for the cancellation: the kernel must not write
                // into `p` after we return.
                CancelIoEx(h, &ov);
                if (GetOverlappedResult(h, &ov, &r, TRUE)) res = IoResult::Ok;   // completed meanwhile
                else {
                    DWORD ce = GetLastError();
                    res = ce == ERROR_OPERATION_ABORTED ? IoResult::Timeout : broken(ce) ? IoResult::Eof : IoResult::Error;
                }
            }
        }
    }
    CloseHandle(ov.hEvent);
    *got = r;
    return res;
}

bool ov_write_all(HANDLE h, const void* p, size_t n, int timeout_ms, HANDLE abort_ev) {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return false;
    ULONGLONG deadline = timeout_ms < 0 ? 0 : GetTickCount64() + ULONGLONG(timeout_ms);
    size_t put = 0;
    bool ok = true;
    while (ok && put < n) {
        ResetEvent(ov.hEvent);
        DWORD want = DWORD(std::min<size_t>(n - put, 1u << 20)), w = 0;
        if (!WriteFile(h, static_cast<const char*>(p) + put, want, &w, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING) { ok = false; break; }
            DWORD left = INFINITE;
            if (timeout_ms >= 0) {
                ULONGLONG now = GetTickCount64();
                left = now >= deadline ? 0 : DWORD(deadline - now);
            }
            HANDLE hs[2] = {ov.hEvent, abort_ev};
            DWORD r = WaitForMultipleObjects(abort_ev ? 2 : 1, hs, FALSE, left);
            if (r != WAIT_OBJECT_0) {
                CancelIoEx(h, &ov);
                GetOverlappedResult(h, &ov, &w, TRUE);
                ok = false;
                break;
            }
            if (!GetOverlappedResult(h, &ov, &w, FALSE)) { ok = false; break; }
        }
        if (w == 0) { ok = false; break; }
        put += w;
    }
    CloseHandle(ov.hEvent);
    return ok;
}

} // namespace win

} // namespace fidenne::platform

#endif
