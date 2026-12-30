// SPDX-License-Identifier: Apache-2.0
// File-system layer (C-08). Paths inside the Core are UTF-8 strings and '/'
// works as the separator on every platform.
//
// Windows: every call converts the path to UTF-16 and uses the extended-length
// form (\\?\C:\... or \\?\UNC\server\share\...), so Korean, emoji and paths
// longer than MAX_PATH (260) work without the system-wide LongPathsEnabled
// opt-in. File names that are not valid UTF-16 (unpaired surrogates) cannot be
// represented in UTF-8 and are skipped by list_dir (counted in `skipped`).
//
// Modes: a mode without group/other bits (0600, 0700) is "private". On POSIX it
// is applied with fchmod/chmod as before; on Windows the object gets a protected
// DACL with one ACE (the current user, full control) and that user as owner,
// which is the analogue of 0600. Any other mode inherits the parent's ACL.
#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fidenne::platform {

struct PathInfo {
    bool is_dir = false;
    bool is_regular = false;
    bool is_link = false;      // symlink (POSIX) / symlink or junction (Windows); only with follow=false
    uint64_t size = 0;
    int64_t mtime_sec = 0;     // Unix seconds
};

struct DirEntry {
    std::string name;          // UTF-8, never "." or ".."
    bool is_dir = false;
    bool is_regular = false;
    bool is_link = false;
};

inline bool private_mode(int mode) { return (mode & 077) == 0; }

// ---- path strings (no file-system access) ----
// Absolute-path and "same folder or below" checks for root and base confinement
// (music roots, detection bases). Pure string functions, so the Windows rules are
// testable on every build; the default style is the one of this OS.
//   Posix:   '/' separates; absolute = starts with '/'; byte-exact comparison.
//   Windows: '/' and '\' both separate; absolute = drive "C:\" / "C:/", UNC
//            "\\server\share", or the extended forms "\\?\C:\..." and "\\?\UNC\server\share";
//            comparison folds ASCII case (NTFS default) and treats the extended
//            and plain spellings of one path as equal. Non-ASCII letters are
//            compared exactly, so a spelling that differs only there is "not below"
//            (a confinement check fails closed).
enum class PathStyle { Posix, Windows };
#if defined(_WIN32)
constexpr PathStyle kNativePathStyle = PathStyle::Windows;
#else
constexpr PathStyle kNativePathStyle = PathStyle::Posix;
#endif

namespace pathstr_detail {
inline bool win_sep(char c) { return c == '/' || c == '\\'; }
inline char fold(char c) { return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c; }
inline bool drive_abs(std::string_view p) {
    return p.size() >= 3 && ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':' && win_sep(p[2]);
}
// "\\server\share[\...]": two separators, a server name, one separator, a share name.
inline bool unc_abs(std::string_view p) {
    if (p.size() < 5 || !win_sep(p[0]) || !win_sep(p[1]) || win_sep(p[2]) || p[2] == '?' || p[2] == '.') return false;
    size_t s = p.find_first_of("/\\", 2);
    return s != std::string_view::npos && s + 1 < p.size() && !win_sep(p[s + 1]);
}
// The plain spelling of an extended path: "\\?\C:\x" -> "C:\x", "\\?\UNC\srv\sh" -> "\\srv\sh". Others unchanged.
inline std::string win_plain(std::string_view p) {
    if (p.size() >= 4 && win_sep(p[0]) && win_sep(p[1]) && (p[2] == '?' || p[2] == '.') && win_sep(p[3])) {
        std::string_view r = p.substr(4);
        if (r.size() >= 4 && fold(r[0]) == 'u' && fold(r[1]) == 'n' && fold(r[2]) == 'c' && win_sep(r[3])) return "\\\\" + std::string(r.substr(4));
        return std::string(r);
    }
    return std::string(p);
}
// One comparable form: '/' separators, folded ASCII case, plain spelling, no trailing separator
// except the one of a drive root ("c:/").
inline std::string win_key(std::string_view p) {
    std::string s;
    for (char c : win_plain(p)) s.push_back(c == '\\' ? '/' : fold(c));
    size_t keep = drive_abs(s) ? 3 : 1;
    while (s.size() > keep && s.back() == '/') s.pop_back();
    return s;
}
// A "." or ".." component (Windows also: a component that ends in a dot or a space, which the OS strips):
// the string is not a canonical path, so a component-wise comparison of it means nothing (review L2).
inline bool has_dot_component(std::string_view p, bool win) {
    size_t i = 0;
    while (i <= p.size()) {
        size_t j = i;
        while (j < p.size() && !(p[j] == '/' || (win && p[j] == '\\'))) ++j;
        std::string_view c = p.substr(i, j - i);
        if (c == "." || c == "..") return true;
        if (win && !c.empty() && (c.back() == '.' || c.back() == ' ')) return true;
        i = j + 1;
    }
    return false;
}
} // namespace pathstr_detail

inline bool is_absolute_path(std::string_view p, PathStyle style = kNativePathStyle) {
    if (p.empty() || p.find('\0') != std::string_view::npos) return false;
    if (style == PathStyle::Posix) return p[0] == '/';
    std::string plain = pathstr_detail::win_plain(p);
    return pathstr_detail::drive_abs(plain) || pathstr_detail::unc_abs(plain);
}

// True when `p` is `base` or lies below it, component-wise ("/a/bc" is not below "/a/b").
// Both should be canonical absolute paths (realpath / the final path of an open handle). A path with a
// "." or ".." component (Windows: or one that ends in a dot or a space) is never below anything: fails closed.
inline bool path_same_or_below(std::string_view p, std::string_view base, PathStyle style = kNativePathStyle) {
    if (!is_absolute_path(p, style) || !is_absolute_path(base, style)) return false;
    std::string a, b;
    if (style == PathStyle::Posix) {
        if (pathstr_detail::has_dot_component(p, false) || pathstr_detail::has_dot_component(base, false)) return false;
        a.assign(p);
        b.assign(base);
        while (b.size() > 1 && b.back() == '/') b.pop_back();
        while (a.size() > 1 && a.back() == '/') a.pop_back();
        if (b == "/") return true;
    } else {
        a = pathstr_detail::win_key(p);
        b = pathstr_detail::win_key(base);
        if (pathstr_detail::has_dot_component(a, true) || pathstr_detail::has_dot_component(b, true)) return false;
        if (b.back() == '/') return a.compare(0, b.size(), b) == 0;   // a drive root "c:/"
    }
    if (a.compare(0, b.size(), b) != 0) return false;
    return a.size() == b.size() || a[b.size()] == '/';
}

// nullopt when the path does not exist or cannot be queried.
std::optional<PathInfo> stat_path(const std::string& path, bool follow = true);
bool exists(const std::string& path);
bool remove_file(const std::string& path);                       // file or symlink (never a directory)
bool remove_dir(const std::string& path);                        // empty directory
// Replaces `to` if it exists (POSIX rename; Windows MoveFileExW with
// MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH, one NTFS rename).
bool rename_replace(const std::string& from, const std::string& to);
bool mkdirs(const std::string& path, int mode);
bool list_dir(const std::string& path, std::vector<DirEntry>& out, size_t* skipped = nullptr);

// Reads a whole regular file of at most `max` bytes.
std::optional<std::vector<uint8_t>> read_file_bounded(const std::string& path, size_t max);
// Temp file in the same directory (created exclusively, never following a link,
// private when `mode` is private, flushed to disk), then renamed over `path`.
// Readers see the old or the new content, never a mix.
bool write_file_atomic(const std::string& path, const uint8_t* p, size_t n, int mode);
FILE* fopen_utf8(const std::string& path, const char* mode);

// Held for the life of the process. false + *busy=true: another process holds it.
// false + *busy=false: this file system has no locks.
class InstanceLock {
public:
    InstanceLock();
    ~InstanceLock();
    bool take(const std::string& path, bool* busy);
#ifdef _WIN32
    // Existing local profile only. Keep the lock and directory handles until exit.
    bool take_existing_profile(const std::string& dir);
    std::optional<std::vector<uint8_t>> read_existing_settings(const std::string& path, size_t limit);
    // Each ID combines the volume serial and the 128-bit Windows file ID.
    // Stable order: profile, lock, settings, auth.db, library.db.
    using ProfileFiles = std::array<std::array<uint8_t, 24>, 5>;
    std::optional<ProfileFiles> pin_existing_files();
    bool holds_clean_database(const std::string& path) const;
    // Only after startup validation. Allow subsequent user-initiated atomic settings writes.
    void finish_existing_startup();
#endif
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// True when only the current user can open `path`: POSIX owner == euid and no
// group/other bits; Windows protected DACL whose only ACE allows the current
// user, and the owner is that user.
bool private_to_user(const std::string& path);

// Directory for temporary test data (TMPDIR / GetTempPathW), without a trailing separator.
std::string temp_dir();

#if defined(_WIN32)
// UTF-8 <-> UTF-16. Invalid input gives false / nullopt (never a lossy conversion).
bool widen(std::string_view utf8, std::wstring& out);
std::optional<std::string> narrow(std::wstring_view w);
// Extended-length absolute UTF-16 path for Win32 file APIs ('/' -> '\', "." and
// ".." resolved by GetFullPathNameW first). Empty on invalid UTF-8.
std::wstring win_path(const std::string& utf8);
#endif

} // namespace fidenne::platform
