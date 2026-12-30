// SPDX-License-Identifier: Apache-2.0
// Event log. Privacy rule (FR-DIAG-02): callers pass an event code plus fields
// that are numbers, enum words or opaque ids only. Never file paths, titles,
// artist names, device names, tokens or audio samples.
#pragma once
#include <cstdint>
#include <initializer_list>
#include <string>
#include <utility>
#include <variant>

namespace fidenne::log {

enum class Level { Debug, Info, Warn, Error };

using Value = std::variant<int64_t, std::string>;  // string must be an enum word or opaque id
struct Field { const char* key; Value value; };

// dir empty: stderr only. Rotation: 10 MiB per file, 5 files, 14 days.
void init(const std::string& dir, bool also_stderr);
void event(Level lv, const char* code, std::initializer_list<Field> fields = {});
std::string last_error_line();
void set_level(Level lv);

inline void info(const char* c, std::initializer_list<Field> f = {}) { event(Level::Info, c, f); }
inline void warn(const char* c, std::initializer_list<Field> f = {}) { event(Level::Warn, c, f); }
inline void error(const char* c, std::initializer_list<Field> f = {}) { event(Level::Error, c, f); }
inline void debug(const char* c, std::initializer_list<Field> f = {}) { event(Level::Debug, c, f); }

// Make an arbitrary string safe for a log field (enum-like words only).
std::string word(const std::string& s);

} // namespace fidenne::log
