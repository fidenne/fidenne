// SPDX-License-Identifier: GPL-3.0-only
// C-02: what the roots service needs from a persistent store (implemented by
// SettingsStore in core/settings.hpp, so the library layer does not depend on it).
#pragma once
#include <string>
#include <vector>

namespace fidenne {

constexpr int kMaxRoots = 32;          // PROTOCOL.md 1.1 `limit`
constexpr int kMaxDismissed = 64;      // auto-detected folders the user removed (never re-added)

// A path settings.json can hold: absolute, at most 4096 bytes, UTF-8, no control characters. A folder on disk can have
// another name (old Latin-1 or EUC-KR names on a NAS); such a folder is never offered or added (defined in roots.cpp).
bool storable_root_path(const std::string& path);

struct RootRecord {
    std::string path;      // canonical absolute path
    std::string origin;    // "user" | "auto"
};

struct RootsState {
    bool configured = false;                 // false until a root was ever saved: first run
    std::vector<RootRecord> roots;
    std::vector<std::string> dismissed;      // paths of auto roots the user removed
};

class RootsStore {
public:
    virtual ~RootsStore() = default;
    // FIDENNE_MUSIC_ROOTS decides the roots: the file cannot change them (reported as `locked`).
    virtual bool roots_locked() const = 0;
    virtual std::vector<std::string> env_roots() const = 0;
    virtual RootsState load_roots() const = 0;
    // Atomic write; false = nothing changed. An entry that is not storable_root_path() is left out and the rest is
    // saved; false when that leaves none of the given roots.
    virtual bool save_roots(const RootsState& s) = 0;
};

} // namespace fidenne
